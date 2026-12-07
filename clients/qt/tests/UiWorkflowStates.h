#pragma once

#include "WorkbenchStateReview.h"
#include "../src/codeintel/LanguageServerClient.h"
#include <QCompleter>
#include <QStandardPaths>

namespace UiWorkflowStates {

using WorkbenchStateReview::action;
using WorkbenchStateReview::failed;
using WorkbenchStateReview::modal;

class QtDialogScope {
public:
    QtDialogScope() { QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, true); }
    ~QtDialogScope() { QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, previous_); }
private:
    const bool previous_ = QCoreApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
};

// Drive Qt's file chooser even when native Windows file dialogs are available.
// The caller always supplies a real fixture file.
template<class Open>
bool pickFile(Open open, const QString& path, const QString& title) {
    const QFileInfo expected(path);
    if (!expected.isFile()) return failed("workflow file chooser: fixture file is missing");
    QtDialogScope dialogs;
    QTimer driver;
    QElapsedTimer elapsed; elapsed.start();
    bool observed = false;
    bool accepted = false;
    QString selected;
    QObject::connect(&driver, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog || dialog->windowTitle() != title) return;
        auto* chooser = qobject_cast<QFileDialog*>(dialog);
        auto* filename = dialog->findChild<QLineEdit*>(QStringLiteral("fileNameEdit"));
        if (!chooser || !filename) {
            driver.stop();
            std::fprintf(stderr, "Workflow file chooser: unexpected %s (%s), fileNameEdit=%d\n",
                dialog->metaObject()->className(), dialog->windowTitle().toUtf8().constData(), bool(filename));
            dialog->reject();
            return;
        }
        if (!observed) {
            observed = true;
            QObject::connect(chooser, &QFileDialog::fileSelected, &driver,
                [&](const QString& value) { selected = value; });
            QObject::connect(chooser, &QDialog::accepted, &driver, [&] { accepted = true; });
            // For visible QFileDialogs selectFile() can preserve the currently
            // focused filename edit. Enter the full path as a user would.
            filename->setFocus();
            filename->setText(QDir::toNativeSeparators(expected.absoluteFilePath()));
            return;
        }
        const auto files = chooser->selectedFiles();
        if (files.size() == 1 && QFileInfo(files.front()) == expected) {
            dialog->accept();
            if (accepted) { driver.stop(); return; }
        }
        if (elapsed.elapsed() > 4500) {
            driver.stop();
            std::fprintf(stderr, "Workflow file chooser: expected %s, edit %s, selection %s\n",
                expected.absoluteFilePath().toUtf8().constData(), filename->text().toUtf8().constData(),
                files.join(QLatin1Char('|')).toUtf8().constData());
            dialog->reject();
        }
    });
    driver.start(25);
    open();
    driver.stop();
    return (accepted && QFileInfo(selected) == expected) || failed("workflow file chooser: confirmed path did not match fixture");
}

template<class Capture, class Settle>
bool reviewGrid(MainWindow& main, SqlDocumentWidget& sql, Capture capture, Settle settle) {
    const QString source = QStringLiteral("-- 离线样例：网格与事务回执\nSELECT ID, NAME FROM EXAMPLE.TEST_TABLE FOR UPDATE");
    sql.editor()->setPlainText(source);
    QueryBatch batch;
    batch.query = true;
    batch.columns = {QStringLiteral("ID"), QStringLiteral("NAME")};
    batch.rows = {{QStringLiteral("1"), QStringLiteral("Alpha")}};
    batch.editContext = {true, QStringLiteral("EXAMPLE"), QStringLiteral("TEST_TABLE"), {QStringLiteral("ID")}, {}, {}};
    UiAppearanceCatalogAccess::loadReviewGrid(sql, std::move(batch));
    settle();
    auto* pane = sql.findChild<QueryResultPane*>(QStringLiteral("queryResultPane"));
    auto* model = pane ? pane->resultModel() : nullptr;
    auto* grid = pane ? pane->tableView() : nullptr;
    if (!grid || !model || !model->isEditable() || model->rowCount() != 1 || !sql.isConnected())
        return failed("workflow grid: offline FOR UPDATE receipt did not create an editable result");
    auto cell = grid->model()->index(0, 1);
    grid->setCurrentIndex(cell);
    if (!grid->model()->setData(cell, QStringLiteral("Beta"), Qt::EditRole) || !sql.hasGridChanges()
        || sql.hasDatabaseTransaction() || sql.transactionDisplay() != QStringLiteral("网格待保存"))
        return failed("workflow grid: local edit did not appear as a grid-only draft");
    capture(main, "result-grid", "离线 FOR UPDATE 结果，选中单元格有本地草稿");
    UiAppearanceCatalogAccess::receiveTransactionState(sql, true);
    settle();
    if (!sql.hasDatabaseTransaction() || !sql.hasGridChanges()
        || sql.transactionDisplay() != QStringLiteral("数据库未提交｜网格待保存"))
        return failed("workflow transaction: pending session receipt lost local edit");
    capture(main, "transaction", "离线会话未提交回执与网格待保存同时存在");
    UiAppearanceCatalogAccess::receiveTransactionState(sql, false);
    settle();
    auto* rollback = action(sql, QStringLiteral("撤销并回滚"));
    if (!rollback || !rollback->isEnabled() || sql.hasDatabaseTransaction() || !sql.hasGridChanges())
        return failed("workflow transaction: completed receipt did not preserve local draft");
    rollback->trigger();
    if (model->data(model->index(0, 1), Qt::EditRole).toString() != QStringLiteral("Alpha")
            || sql.hasPendingTransaction()) return failed("workflow grid: local rollback did not restore original cell");

    return true;
}

template<class Capture, class Settle>
bool reviewImport(SqlDocumentWidget& sql, Capture capture, Settle settle) {
    auto* pane = sql.findChild<QueryResultPane*>(QStringLiteral("queryResultPane"));
    auto* model = pane ? pane->resultModel() : nullptr;
    if (!model || !model->isEditable() || model->rowCount() != 1 || sql.hasPendingTransaction())
        return failed("workflow import: editable result fixture unavailable");
    QTemporaryDir directory;
    QFile csv(directory.filePath(QStringLiteral("review.csv")));
    const QByteArray content = QByteArrayLiteral("ID,NAME\n2,Imported\n");
    if (!directory.isValid() || !csv.open(QIODevice::WriteOnly)
            || csv.write(content) != content.size()) return failed("workflow import: temporary CSV write failed");
    csv.close();
    auto* import = action(sql, QStringLiteral("导入"));
    if (!import || !import->isEnabled()) return failed("workflow import: import action unavailable");
    // The parse watcher can open a blocking QMessageBox before the outer
    // action returns. Keep both observers armed and Qt-owned for the full call.
    QtDialogScope dialogs;
    bool imported = false;
    QElapsedTimer elapsed; elapsed.start();
    QTimer receipt;
    receipt.setInterval(10);
    QObject::connect(&receipt, &QTimer::timeout, [&] {
        auto* message = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!message || message->parentWidget() != &sql) return;
        const QString title = message->windowTitle();
        if (title != QStringLiteral("导入预览") && title != QStringLiteral("导入失败") && title != QStringLiteral("导入已停止"))
            return;
        receipt.stop();
        const QString body = WorkbenchStateReview::messageBody(*message);
        imported = title == QStringLiteral("导入预览")
            && body.contains(QStringLiteral("已追加 1 行")) && model->rowCount() == 2
            && model->data(model->index(1, 1), Qt::EditRole).toString() == QStringLiteral("Imported");
        if (imported) capture(*message, "result-import", "离线 CSV 解析后已追加一行待提交草稿");
        else std::fprintf(stderr, "Workflow import receipt: %s: %s\n",
            title.toUtf8().constData(), body.toUtf8().constData());
        message->accept();
    });
    receipt.start();
    const bool picked = pickFile([&] { import->trigger(); }, csv.fileName(), QStringLiteral("导入 CSV／TSV"));
    elapsed.restart();
    while (receipt.isActive() && elapsed.elapsed() < 5000) settle();
    if (!picked) return failed("workflow import: CSV file was not selected");
    if (!imported || !sql.hasGridChanges()) return failed("workflow import: preview or imported draft missing");
    sql.rollbackTransaction();
    return (model->rowCount() == 1 && !sql.hasPendingTransaction()) || failed("workflow import: discard did not remove imported draft");
}

template<class Capture>
bool reviewVariables(SqlDocumentWidget& sql, Capture capture) {
    const QString original = QStringLiteral("SELECT &review_value FROM DUAL");
    sql.editor()->setPlainText(original);
    sql.setPredefinedVariables({{QStringLiteral("review_value"), QStringLiteral("42")}});
    auto* execute = action(sql, QStringLiteral("执行 SQL"));
    if (!execute || !execute->isEnabled()) return failed("workflow variables: normal SQL execution action unavailable");
    if (!modal([&] { execute->trigger(); }, [&](QDialog& dialog) {
        auto* box = qobject_cast<QMessageBox*>(&dialog);
        auto* preview = dialog.findChild<QPlainTextEdit*>();
        if (!box || !preview || !preview->isReadOnly() || preview->toPlainText() != QStringLiteral("SELECT 42 FROM DUAL")
            || box->defaultButton() != box->button(QMessageBox::Cancel)) return false;
        capture(dialog, "command-vars", "核对变量替换结果并取消发送");
        box->button(QMessageBox::Cancel)->click();
        return true;
    })) return failed("workflow variables: substituted SQL or default cancel mismatch");
    auto* log = sql.findChild<QPlainTextEdit*>(QStringLiteral("sqlOutput"));
    return (log && log->toPlainText().contains(QStringLiteral("变量替换结果未确认，语句未发送"))
        && sql.editor()->toPlainText() == original) || failed("workflow variables: cancel lost draft or cancellation receipt");
}

template<class Capture>
bool reviewAsset(MainWindow& main, Capture capture) {
    const auto runtime = QDir(QCoreApplication::applicationDirPath());
    QString path;
    QStringList fixtures{qEnvironmentVariable("REID_TEST_WINDOW_ASSET")};
#ifdef REID_TEST_WINDOW_ASSET
    fixtures.append(QString::fromUtf8(REID_TEST_WINDOW_ASSET));
#endif
    fixtures.append(runtime.filePath(QStringLiteral("test-fixtures/test-window-v3.dmtst")));
    for (const QString& candidate : fixtures) {
        if (QFileInfo(candidate).isFile()) { path = QFileInfo(candidate).absoluteFilePath(); break; }
    }
    if (path.isEmpty()) return failed("workflow asset: test-fixtures/test-window-v3.dmtst is missing");
    auto* open = main.findChild<QAction*>(QStringLiteral("open"));
    auto* tabs = main.findChild<QTabWidget*>(QStringLiteral("documentTabs"));
    if (!open || !tabs || !pickFile([&] { open->trigger(); }, path, QStringLiteral("打开文件")))
        return failed("workflow asset: open file action failed");
    auto* test = qobject_cast<TestDocumentWidget*>(tabs->currentWidget());
    if (!test || QFileInfo(test->filePath()) != QFileInfo(path) || test->key().schema != QStringLiteral("APP")
        || test->key().name != QStringLiteral("PKG") || !test->scriptText().contains(QStringLiteral("\"CALC\"(:P_IN)"))
        || test->isConnected() || test->isModified())
        return failed("workflow asset: loaded fixture target, script, or disconnected state mismatch");
    capture(main, "test-asset", "打开 Test Script v3 的 APP.PKG 函数脚本，等待连接后匹配目标参数");
    emit tabs->tabCloseRequested(tabs->currentIndex());
    return tabs->indexOf(test) < 0 || failed("workflow asset: unchanged fixture did not close");
}

template<class Capture, class Settle>
bool reviewRecovery(Capture capture, Settle settle) {
    if (!QStandardPaths::isTestModeEnabled()) return failed("workspace recovery requires isolated test settings");
    QString snapshot;
    {
        MainWindow source(nullptr, false, true);
        auto* sql = source.findChild<SqlDocumentWidget*>();
        if (!sql) return failed("workspace recovery: source SQL document missing");
        sql->editor()->insertPlainText(QStringLiteral("SELECT 'workspace draft' FROM DUAL"));
        modal([&] { snapshot = UiAppearanceCatalogAccess::snapshotForReview(source); },
              [](QDialog&) { return false; });
        if (snapshot.isEmpty()) return failed("workspace recovery: isolated instance snapshot not saved");
    }
    MainWindow target(nullptr, false);
    target.resize(1100, 740); target.show(); settle();
    auto* history = target.findChild<QAction*>(QStringLiteral("openWorkspaceHistoryAction"));
    auto* tabs = target.findChild<QTabWidget*>(QStringLiteral("documentTabs"));
    if (!history || !history->isEnabled() || !tabs) return failed("workspace recovery: history menu unavailable");
    bool observed = modal([&] { history->trigger(); }, [&](QDialog& dialog) {
        auto* list = dialog.findChild<QTreeWidget*>(QStringLiteral("workspaceHistoryList"));
        auto* restore = dialog.findChild<QPushButton*>(QStringLiteral("restoreWorkspaceInstances"));
        if (!list || !restore) return false;
        list->clearSelection();
        if (restore->isEnabled()) return false;
        for (int row = 0; row < list->topLevelItemCount(); ++row) {
            auto* item = list->topLevelItem(row);
            if (item->data(0, Qt::UserRole).toString() != snapshot) continue;
            list->setCurrentItem(item);
            item->setSelected(true);
            if (item->isDisabled() || !restore->isEnabled() || item->text(2) != QStringLiteral("1"))
                return false;
            capture(dialog, "workspace-recovery", "从工作台窗口历史选中含 SQL 草稿的已关闭实例，取消恢复");
            return true;
        }
        return false;
    });
    return (observed && tabs->count() == 0) || failed("workspace recovery: snapshot selection or cancellation mismatch");
}

template<class Capture>
bool reviewObjectSearch(MainWindow& main, Capture capture) {
    return UiAppearanceCatalogAccess::withObjectBrowserReceipt(main, [&] {
        auto* search = main.findChild<QAction*>(QStringLiteral("searchDatabaseObjectsAction"));
        auto* filter = main.findChild<QLineEdit*>(QStringLiteral("objectBrowserFilter"));
        if (!search || !search->isEnabled() || !filter) return false;
        const QString previous = filter->text();
        const bool shown = modal([&] { search->trigger(); }, [&](QDialog& dialog) {
            auto* input = qobject_cast<QInputDialog*>(&dialog);
            if (!input || input->windowTitle() != QStringLiteral("搜索对象")
                    || !input->labelText().contains(QStringLiteral("跨 Schema"))) return false;
            input->setTextValue(QStringLiteral("DBMS_XMLDOM"));
            capture(dialog, "object-search", "跨 Schema 对象搜索，取消后保留原筛选条件");
            return true;
        });
        return shown && filter->text() == previous;
    }) || failed("workflow object search: cancel changed filter, sent a query, or missed the native prompt");
}

template<class Capture, class Settle>
bool reviewPassword(Capture capture, Settle settle) {
    UserEditorDocumentWidget user(QStringLiteral("OFFLINE_EXAMPLE"));
    user.resize(920, 640); user.show();
    UiAppearanceCatalogAccess::receiveUserEditorState(user); settle();
    auto* edit = WorkbenchStateReview::button(user, QStringLiteral("修改密码…"));
    if (!edit || !edit->isEnabled()) return failed("workflow password: edit action not enabled after offline receipt");
    const bool cancelled = modal([&] { edit->click(); }, [&](QDialog& dialog) {
        const auto fields = dialog.findChildren<QLineEdit*>();
        auto* buttons = dialog.findChild<QDialogButtonBox*>();
        if (fields.size() != 2 || !buttons || !buttons->button(QDialogButtonBox::Cancel)
            || dialog.windowTitle() != QStringLiteral("修改用户密码")) return false;
        for (auto* field : fields)
            if (field->echoMode() != QLineEdit::Password || !field->text().isEmpty()) return false;
        capture(dialog, "password-change", "离线用户编辑器打开修改密码，两栏均为空，取消返回");
        buttons->button(QDialogButtonBox::Cancel)->click();
        return true;
    });
    return (cancelled && !user.isBusy() && !user.hasUnsavedChanges() && edit->isEnabled())
        || failed("workflow password: native masked fields or unchanged state after cancel mismatch");
}

template<class Capture, class Settle>
bool reviewTestData(Capture capture, Settle settle) {
    QtDialogScope dialogs;
    MainWindow main(nullptr, false);
    main.resize(1152, 760); main.show(); settle();
    const ObjectKey key{QStringLiteral("offline-test-data"), QStringLiteral("EXAMPLE"),
        DatabaseObjectType::Table, QStringLiteral("SAMPLE_TABLE")};
    MetadataColumn id; id.name = QStringLiteral("ID"); id.dataType = QStringLiteral("INT"); id.nullable = false;
    MetadataColumn note; note.name = QStringLiteral("NOTES"); note.dataType = QStringLiteral("VARCHAR"); note.length = QStringLiteral("40");
    return UiAppearanceCatalogAccess::withTestDataColumns(main, key, {id, note},
        [&](ObjectDetailsWidget& details, auto deliverColumns) {
        auto* start = WorkbenchStateReview::button(details, QStringLiteral("生成测试数据…"));
        if (!start || !start->isEnabled()) return failed("J07: object detail test data action unavailable");
        capture(main, "object-details", "J07 从 EXAMPLE.SAMPLE_TABLE 对象详情打开测试数据生成");
        start->click();
        if (!deliverColumns()) return failed("J07: column request key or response mismatch");
        auto* dialog = main.findChild<TestDataDialog*>(QStringLiteral("testDataDialog"));
        if (!dialog || !dialog->isVisible()) return failed("J07: column response did not open generator");
        auto* columns = dialog->findChild<QTableWidget*>(QStringLiteral("testDataColumnsTable"));
        auto* count = dialog->findChild<QSpinBox*>();
        auto* generate = WorkbenchStateReview::button(*dialog, QStringLiteral("生成预览"));
        auto* open = WorkbenchStateReview::button(*dialog, QStringLiteral("SQL 窗口"));
        auto* preview = dialog->findChild<QPlainTextEdit*>(QStringLiteral("testDataSqlPreview"));
        auto* status = dialog->findChild<QLabel*>(QStringLiteral("testDataState"));
        if (!columns || columns->rowCount() != 2 || !count || !generate || !open || !preview
            || !status || !columns->item(0, 0) || !columns->item(1, 0) || open->isEnabled())
            return failed("J07: expected two actual column rules and an empty preview");
        count->setValue(2);
        columns->item(0, 0)->setCheckState(Qt::Unchecked);
        bool invalid = false;
        QTimer validation;
        validation.setInterval(10);
        QObject::connect(&validation, &QTimer::timeout, [&] {
            auto* message = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!message || message->parentWidget() != dialog || message->windowTitle() != QStringLiteral("无法生成测试数据"))
                return;
            validation.stop();
            const QString body = WorkbenchStateReview::messageBody(*message);
            invalid = body.contains(QStringLiteral("非空列 ID")) && status->text().contains(QStringLiteral("非空列 ID"))
                && preview->toPlainText().isEmpty() && !open->isEnabled();
            if (invalid) capture(*message, "test-data", "J07 缺少非空 ID 列，确认错误明确指出该列");
            else std::fprintf(stderr, "J07 invalid rule: body=%s, status=%s, previewLength=%lld, open=%d\n",
                body.toUtf8().constData(), status->text().toUtf8().constData(),
                static_cast<long long>(preview->toPlainText().size()), open->isEnabled());
            message->accept();
        });
        validation.start(); generate->click();
        QElapsedTimer wait; wait.start();
        while (validation.isActive() && wait.elapsed() < 4000) settle();
        if (!invalid) {
            std::fprintf(stderr, "J07 rule validation: state=%s, ID selected=%d, warning observed=%d\n",
                status->text().toUtf8().constData(), columns->item(0, 0)->checkState() == Qt::Checked,
                !validation.isActive());
            return failed("J07: missing mandatory column diagnostic");
        }
        columns->item(0, 0)->setCheckState(Qt::Checked);
        columns->item(1, 0)->setCheckState(Qt::Unchecked);
        generate->click();
        wait.restart();
        while (!open->isEnabled() && wait.elapsed() < 4000) settle();
        const QString script = preview->toPlainText();
        if (script.count(QStringLiteral("INSERT INTO \"EXAMPLE\".\"SAMPLE_TABLE\" (\"ID\") VALUES (")) != 2
            || script.contains(QStringLiteral("NOTES")) || !open->isEnabled())
            return failed("J07: preview did not use the chosen two rows and ID column");
        capture(*dialog, "test-data", "J07 修正规则后预览两条仅含 ID 的 INSERT");
        open->click();
        auto* tabs = main.findChild<QTabWidget*>(QStringLiteral("documentTabs"));
        auto* sql = tabs ? qobject_cast<SqlDocumentWidget*>(tabs->currentWidget()) : nullptr;
        if (!sql || sql->editor()->isReadOnly() || sql->editor()->toPlainText() != script
            || sql->isConnected() || !UiAppearanceCatalogAccess::untouchedExecution(*sql))
            return failed("J07: generated SQL not opened as an unexecuted editable draft");
        sql->editor()->moveCursor(QTextCursor::End);
        sql->editor()->insertPlainText(QStringLiteral("\n-- 已核对生成规则"));
        if (!sql->isModified() || !UiAppearanceCatalogAccess::untouchedExecution(*sql))
            return failed("J07: editing generated SQL did not remain local");
        capture(main, "sql", "J07 测试数据脚本已进入 SQL 草稿，手动编辑后执行计数仍为零");
        return true;
    });
}

template<class Capture, class Settle>
bool reviewCompletion(MainWindow& main, SqlEditor& editor, Capture capture, Settle settle) {
    auto* complete = action(main, QStringLiteral("代码补全"));
    auto* completer = editor.findChild<QCompleter*>();
    if (!complete || !complete->isEnabled() || !completer) return failed("workflow completion: menu action or popup missing");
    editor.setPlainText(QStringLiteral("SEL"));
    editor.moveCursor(QTextCursor::End);
    QApplication::setActiveWindow(&main);
    editor.setFocus();
    settle();
    if (!editor.hasFocus() || editor.textCursor().position() != 3)
        return failed("workflow completion: active command editor did not acquire keyboard focus at SEL");
    QObject observer;
    QStringList labels;
    bool replied = false;
    QObject::connect(LanguageServerClient::instance(), &LanguageServerClient::completionReady, &observer,
        [&](SqlEditor* source, const QStringList& words, const QStringList&, qint64) {
            if (source == &editor) { replied = true; labels = words; }
        });
    auto* popup = completer->popup();
    QElapsedTimer elapsed; elapsed.start();
    complete->trigger();
    qint64 retryAt = 2000;
    while ((!replied || !popup->isVisible()) && elapsed.elapsed() < 10000) {
        settle();
        if (!replied && elapsed.elapsed() >= retryAt) {
            if (popup->isVisible()) popup->hide();
            editor.setFocus();
            complete->trigger();
            retryAt += 2000;
        }
    }
    if (!replied || !labels.contains(QStringLiteral("SELECT")) || !popup->isVisible()) {
        std::fprintf(stderr, "Workflow completion: response=%d, SELECT=%d, popup=%d, focus=%d, prefix=%s, candidates=%lld\n",
            replied, labels.contains(QStringLiteral("SELECT")), popup->isVisible(), editor.hasFocus(),
            completer->completionPrefix().toUtf8().constData(), static_cast<long long>(labels.size()));
        popup->hide();
        return failed("workflow completion: native command action, SELECT response, or popup visibility mismatch");
    }
    QModelIndex select;
    for (int row = 0; row < popup->model()->rowCount(); ++row) {
        const auto item = popup->model()->index(row, 0);
        if (item.data(Qt::UserRole).toString().compare(QStringLiteral("SELECT"), Qt::CaseInsensitive) == 0) {
            select = item; break;
        }
    }
    if (!select.isValid()) { popup->hide(); return failed("workflow completion: SELECT keyword missing"); }
    popup->setCurrentIndex(select);
    capture(*popup, "code-intel", "命令编辑器用工作台补全菜单选中 SELECT 关键字");
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(popup, &enter);
    settle();
    return (editor.toPlainText().trimmed().compare(QStringLiteral("SELECT"), Qt::CaseInsensitive) == 0
        && !popup->isVisible()) || failed("workflow completion: selected keyword was not inserted");
}

template<class Capture, class Settle>
bool reviewPublishing(CommandDocumentWidget& command, SqlEditor& editor, Capture capture, Settle settle) {
    QTemporaryDir directory;
    QFile script(directory.filePath(QStringLiteral("review-script.sql")));
    const QByteArray text = QByteArrayLiteral("PROMPT offline command\nSET LINESIZE 0\n");
    const auto units = CommandScript::parse(QString::fromUtf8(text), script.fileName());
    if (!directory.isValid() || units.size() != 2 || units.front().type != CommandUnitType::Prompt
        || units.back().type != CommandUnitType::Unsupported || !script.open(QIODevice::WriteOnly)
        || script.write(text) != text.size()) return failed("workflow publish: expected two client-only fixture commands");
    script.close();
    auto* tree = command.findChild<QTreeWidget*>(QStringLiteral("commandErrorTree"));
    auto* tabs = command.findChild<QTabWidget*>(QStringLiteral("commandOutputTabs"));
    auto* toggle = command.findChild<QToolButton*>(QStringLiteral("commandOutputToggle"));
    if (!tree || !tabs || !toggle) return failed("workflow publish: missing error tree or output controls");
    editor.setPlainText(QStringLiteral("@ \"%1\"").arg(script.fileName()));
    UiAppearanceCatalogAccess::receiveCommandState(command); settle();
    if (!command.isConnected()) return failed("workflow publish: offline state did not enable script processing");
    QTimer dismiss;
    dismiss.setInterval(60);
    QObject::connect(&dismiss, &QTimer::timeout, [&] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()); WorkbenchStateReview::ownsDialog(command, dialog)) {
            std::fprintf(stderr, "Unexpected offline publish dialog: %s\n", dialog->windowTitle().toUtf8().constData());
            dialog->reject();
        }
    });
    dismiss.start();
    command.executeAll();
    QElapsedTimer wait; wait.start();
    while ((command.isBusy() || !tree->topLevelItemCount()) && wait.elapsed() < 6000) settle();
    dismiss.stop();
    if (tree->topLevelItemCount() != 1 || command.isBusy()) return failed("workflow publish: local unsupported command not reported");
    if (!tabs->isVisible()) toggle->click();
    tabs->setCurrentIndex(1); settle();
    auto* item = tree->topLevelItem(0);
    const QPoint point = tree->visualItemRect(item).center();
    if (item->text(0) != QStringLiteral("review-script.sql") || item->data(0, Qt::UserRole + 1).toInt() != 2
            || tree->itemAt(point) != item) return failed("workflow publish: error item file/line mismatch");
    bool shown = false;
    QTimer menuObserver;
    menuObserver.setSingleShot(true);
    QObject::connect(&menuObserver, &QTimer::timeout, [&] {
        auto* menu = tree->findChild<QMenu*>(QStringLiteral("commandErrorContextMenu"));
        if (!menu) return;
        auto* diagnostic = menu->findChild<QAction*>(QStringLiteral("commandViewErrorDiagnosticAction"));
        menu->hide();
        if (!diagnostic || !diagnostic->isEnabled()) return;
        shown = modal([&] { diagnostic->trigger(); }, [&](QDialog& dialog) {
            auto* detail = dialog.findChild<QPlainTextEdit*>();
            if (!detail || !detail->isReadOnly() || !detail->toPlainText().contains(QStringLiteral("review-script.sql"))
                || !detail->toPlainText().contains(QStringLiteral("SET LINESIZE 0"))) return false;
            capture(dialog, "publish-detail", "本地脚本第 2 行的客户端命令不受支持，查看原始发布诊断");
            return true;
        });
    });
    menuObserver.start(40);
    emit tree->customContextMenuRequested(point);
    return shown || failed("workflow publish: error context menu or diagnostic text unavailable");
}

} // namespace UiWorkflowStates

template<class Capture, class Settle>
bool reviewUiWorkflowStates(MainWindow&, Capture capture, Settle settle) {
    MainWindow isolated(nullptr, false, true);
    isolated.resize(1280, 800); isolated.show(); settle();
    auto* sql = isolated.findChild<SqlDocumentWidget*>();
    if (!sql) return UiWorkflowStates::failed("workflow: initial SQL document missing");
    bool passed = UiWorkflowStates::reviewGrid(isolated, *sql, capture, settle);
    passed &= UiWorkflowStates::reviewImport(*sql, capture, settle);
    passed &= UiWorkflowStates::reviewVariables(*sql, capture);
    passed &= UiWorkflowStates::reviewAsset(isolated, capture);
    passed &= UiWorkflowStates::reviewRecovery(capture, settle);
    passed &= UiWorkflowStates::reviewObjectSearch(isolated, capture);
    passed &= UiWorkflowStates::reviewPassword(capture, settle);
    passed &= UiWorkflowStates::reviewTestData(capture, settle);
    isolated.raise(); isolated.activateWindow(); settle();
    auto* create = UiWorkflowStates::action(isolated, QStringLiteral("新建命令窗口"));
    if (!create || !create->isEnabled()) return UiWorkflowStates::failed("workflow command: new command action unavailable");
    create->trigger();
    auto* command = isolated.findChild<CommandDocumentWidget*>();
    auto* editor = command ? command->findChild<SqlEditor*>(QStringLiteral("commandEditor")) : nullptr;
    if (!editor) return UiWorkflowStates::failed("workflow command: new command editor missing");
    passed &= UiWorkflowStates::reviewCompletion(isolated, *editor, capture, settle);
    passed &= UiWorkflowStates::reviewPublishing(*command, *editor, capture, settle);
    return passed;
}
