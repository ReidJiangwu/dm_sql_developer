#pragma once

#include "../src/ui/ObjectDropProgressDialog.h"
#include "../src/ui/ResultLobFileDialog.h"
#include "../src/data/PackageBodyBackupStore.h"
#include <QContextMenuEvent>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFileSystemModel>
#include <QFormLayout>
#include <QTemporaryDir>
#include <cstdio>

namespace WorkbenchStateReview {

inline bool ownsDialog(const QWidget& owner, const QWidget* dialog) {
    for (const auto* parent = dialog ? dialog->parentWidget() : nullptr; parent; parent = parent->parentWidget())
        if (parent == &owner) return true;
    return false;
}

inline QString messageBody(const QMessageBox& message) {
    return message.informativeText().isEmpty() ? message.text() : message.informativeText();
}

inline bool failed(const char* reason) {
    std::fprintf(stderr, "Workbench state review failed: %s\n", reason);
    std::fflush(stderr);
    return false;
}

inline QAction* action(QWidget& widget, const QString& text) {
    for (auto* item : widget.findChildren<QAction*>())
        if (item->text() == text) return item;
    return nullptr;
}

inline QPushButton* button(QWidget& widget, const QString& text) {
    for (auto* item : widget.findChildren<QPushButton*>())
        if (item->text() == text) return item;
    return nullptr;
}

// The timer lives only for the duration of the triggering command. An action
// which no longer opens a dialog fails without leaving a callback outstanding.
template<class Open, class Inspect>
bool modal(Open open, Inspect inspect) {
    bool observed = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            QTimer nestedGuard;
            nestedGuard.setInterval(250);
            bool unexpectedModal = false;
            QObject::connect(&nestedGuard, &QTimer::timeout, [&] {
                auto* nested = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (nested && nested != dialog && ownsDialog(*dialog, nested)) {
                    unexpectedModal = true;
                    std::fprintf(stderr, "Unexpected nested dialog: %s\n",
                        nested->windowTitle().toUtf8().constData());
                    nested->reject();
                }
            });
            nestedGuard.start();
            observed = inspect(*dialog);
            observed &= !unexpectedModal;
            if (dialog->isVisible()) dialog->reject();
        }
    });
    timer.start(40);
    open();
    return observed;
}

template<class Capture, class Settle>
bool reviewCompilation(Capture capture, Settle settle) {
    ObjectKey package{"catalog-offline", "EXAMPLE", DatabaseObjectType::Package, "REVIEW_API"};
    ObjectKey body = package; body.type = DatabaseObjectType::PackageBody;
    ProgramDocumentWidget editor(package);
    editor.resize(1100, 740);
    editor.applySource({package, "CREATE OR REPLACE PACKAGE REVIEW_API AS\nEND;", false});
    editor.applySource({body, "CREATE OR REPLACE PACKAGE BODY REVIEW_API AS\nBEGIN\nBAD_CALL;\nEND;", false});
    (void)editor.applyCompileResult({body, false, -2193, 3, 1, QStringLiteral("离线诊断样例：调用未声明")});
    editor.show(); settle();
    auto* errors = editor.findChild<QTableWidget*>("programCompileErrors");
    auto* tabs = editor.findChild<QTabWidget*>("programSourceTabs");
    auto* text = editor.findChild<SqlEditor*>("programBodyEditor");
    if (!errors || errors->rowCount() != 1 || !text || !tabs) return false;
    tabs->setCurrentIndex(0);
    errors->selectRow(0);
    emit errors->cellDoubleClicked(0, 5);
    if (!(editor.currentKey() == body) || !text->textCursor().block().text().contains("BAD_CALL")) return false;
    capture(editor, "compile-result", "离线编译诊断定位到包体错误行");
    return true;
}

template<class Capture, class Settle>
bool reviewSequence(Capture capture, Settle settle) {
    const ObjectKey key{"catalog-offline", "EXAMPLE", DatabaseObjectType::Sequence, "REVIEW_SEQ"};
    ObjectDetailsWidget sequence(key);
    sequence.resize(1024, 640);
    sequence.show(); settle();
    const QString base = "CREATE SEQUENCE EXAMPLE.REVIEW_SEQ INCREMENT BY 1";
    const QString other = "CREATE SEQUENCE EXAMPLE.REVIEW_SEQ INCREMENT BY 5";
    sequence.setObjectDdl(base);
    auto* compare = sequence.findChild<QPushButton*>("objectCompareConnections");
    if (!compare || !compare->isEnabled()) return false;
    QObject::connect(&sequence, &ObjectDetailsWidget::comparisonRequested, &sequence, [&](ObjectKey requested) {
        ObjectDdlComparison values;
        values.sourceKey = requested; values.targetKey = requested;
        values.sourceDdl = base; values.targetDdl = other;
        sequence.setDdlComparison(values);
    });
    return modal([&] { compare->click(); }, [&](QDialog& dialog) {
        auto editors = dialog.findChildren<SqlEditor*>();
        if (editors.size() != 2 || editors.first()->toPlainText() != base
                || editors.last()->toPlainText() != other || !editors.last()->isReadOnly()) return false;
        capture(dialog, "sequence", "两个离线样例定义的序列增量对照");
        return true;
    });
}

template<class Capture>
bool reviewWorkspaceNaming(MainWindow& main, QTreeView& tree, QTabWidget& docs,
        const QPersistentModelIndex& source, const QTemporaryDir& directory, Capture capture) {
    auto* original = qobject_cast<SqlDocumentWidget*>(docs.currentWidget());
    if (!original) return failed("J31: original SQL document missing");
    const QString originalSql = original->editor()->toPlainText();
    const int originalCount = docs.count();
    const QString fileName = QStringLiteral("review-named");
    const QString path = directory.filePath(fileName + QStringLiteral(".sql"));
    enum class Choice { Cancel, Create, Duplicate };
    const auto invoke = [&](Choice choice) {
        bool named = false;
        bool warned = false;
        bool unexpected = false;
        const QString name = choice == Choice::Cancel ? QStringLiteral("cancelled-name") : fileName;
        QTimer menuDriver;
        menuDriver.setSingleShot(true);
        QObject::connect(&menuDriver, &QTimer::timeout, [&] {
            auto* menu = tree.findChild<QMenu*>(QString(), Qt::FindDirectChildrenOnly);
            if (!menu) return;
            auto* create = action(*menu, QStringLiteral("新建 SQL 文件"));
            if (create && choice == Choice::Cancel)
                capture(*menu, "workspace-nav", "J31 文件树右键菜单中的新建 SQL 文件");
            menu->hide();
            if (create && create->isEnabled()) create->trigger();
        });
        QTimer response;
        response.setInterval(25);
        QObject::connect(&response, &QTimer::timeout, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!ownsDialog(main, dialog)) return;
            if (auto* input = qobject_cast<QInputDialog*>(dialog); input && !named
                    && input->windowTitle() == QStringLiteral("新建 SQL 文件")) {
                named = true;
                input->setTextValue(name);
                if (choice == Choice::Cancel) {
                    capture(*input, "input-prompt", "J31 输入文件名后取消创建");
                    input->reject();
                } else {
                    if (choice == Choice::Create) capture(*input, "input-prompt", "J31 确认 SQL 文件名，自动添加扩展名");
                    input->accept();
                }
                return;
            }
            auto* warning = qobject_cast<QMessageBox*>(dialog);
            warned = choice == Choice::Duplicate && warning && warning->icon() == QMessageBox::Warning
                && warning->windowTitle() == QStringLiteral("新建文件失败") && !messageBody(*warning).trimmed().isEmpty()
                && messageBody(*warning) != warning->windowTitle();
            if (warned) capture(*warning, "message-2", "J31 同名文件已存在，显示文件系统错误并保留原内容");
            else unexpected = true;
            dialog->reject();
        });
        const QPoint point = tree.visualRect(source).center();
        if (tree.indexAt(point) != source) return false;
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, tree.viewport()->mapToGlobal(point));
        response.start(); menuDriver.start(30);
        QApplication::sendEvent(tree.viewport(), &context);
        return named && !unexpected && warned == (choice == Choice::Duplicate);
    };
    if (!invoke(Choice::Cancel) || docs.currentWidget() != original || docs.count() != originalCount
        || original->editor()->toPlainText() != originalSql || QFileInfo::exists(directory.filePath("cancelled-name.sql")))
        return failed("J31: cancelling changed the active document or created a file");
    if (!invoke(Choice::Create)) return failed("J31: context action did not accept the entered filename");
    auto* created = qobject_cast<SqlDocumentWidget*>(docs.currentWidget());
    if (!created || created == original || docs.count() != originalCount + 1 || !QFileInfo(path).isFile()
            || QFileInfo(created->filePath()) != QFileInfo(path) || created->editor()->isReadOnly())
        return failed("J31: accepted name did not create and open the matching SQL file");
    const QString contents = QStringLiteral("SELECT 'J31 saved contents' FROM DUAL;");
    auto* save = main.findChild<QAction*>(QStringLiteral("save"));
    created->editor()->insertPlainText(contents);
    if (!save || !save->isEnabled()) return failed("J31: save action unavailable");
    save->trigger();
    QFile persisted(path);
    if (created->isModified() || !persisted.open(QIODevice::ReadOnly) || persisted.readAll() != contents.toUtf8())
        return failed("J31: saved file differs from entered SQL");
    persisted.close();
    if (!invoke(Choice::Duplicate) || docs.currentWidget() != created || docs.count() != originalCount + 1
            || !persisted.open(QIODevice::ReadOnly) || persisted.readAll() != contents.toUtf8())
        return failed("J31: duplicate failed to warn or changed original file/tab");
    persisted.close();
    emit docs.tabCloseRequested(docs.currentIndex());
    auto* files = qobject_cast<QFileSystemModel*>(tree.model());
    const QModelIndex saved = files ? files->index(path) : QModelIndex();
    if (!saved.isValid()) return failed("J31: saved file unavailable in workspace tree");
    tree.setCurrentIndex(saved); emit tree.doubleClicked(saved);
    auto* reopened = qobject_cast<SqlDocumentWidget*>(docs.currentWidget());
    if (!reopened || QFileInfo(reopened->filePath()) != QFileInfo(path) || reopened->editor()->toPlainText() != contents)
        return failed("J31: reopening named file did not read back its saved SQL");
    capture(main, "workspace-nav", "J31 从工作区重新打开同名创建未覆盖的文件并核对 SQL");
    emit docs.tabCloseRequested(docs.currentIndex());
    docs.setCurrentWidget(original);
    return original->editor()->toPlainText() == originalSql || failed("J31: original workspace document changed");
}

template<class Capture, class Settle>
bool reviewFileNavigation(MainWindow& main, Capture capture, Settle settle) {
    auto* tree = main.findChild<QTreeView*>("workspaceTree");
    auto* navigation = main.findChild<QTabWidget*>("navigationTabs");
    auto* docs = main.findChild<QTabWidget*>("documentTabs");
    if (!tree || !navigation || !docs) return false;
    auto* navigate = main.findChild<QAction*>("splitFilesLayoutAction");
    auto* create = main.findChild<QAction*>("newSql");
    if (!navigate || !create) return false;
    auto* files = qobject_cast<QFileSystemModel*>(tree->model());
    if (!files) return false;
    QTemporaryDir directory;
    QFile file(directory.filePath("review-workspace.sql"));
    if (!directory.isValid() || !file.open(QIODevice::WriteOnly)) return false;
    const QByteArray text("SELECT 'offline workspace' FROM DUAL;");
    if (file.write(text) != text.size()) return false;
    file.close();
    const QString oldPath = files->rootPath();
    const QPersistentModelIndex oldRoot(tree->rootIndex());
    const int oldPage = navigation->currentIndex();
    QWidget* oldDocument = docs->currentWidget();
    create->trigger();
    navigate->trigger();
    tree->setRootIndex(files->setRootPath(directory.path()));
    QElapsedTimer wait; wait.start();
    while (files->rowCount(tree->rootIndex()) == 0 && wait.elapsed() < 1500) settle();
    const QModelIndex index = files->index(file.fileName());
    bool opened = index.isValid() && tree->isVisible();
    if (opened) {
        tree->setCurrentIndex(index);
        emit tree->doubleClicked(index);
        auto* loaded = qobject_cast<SqlDocumentWidget*>(docs->currentWidget());
        opened = loaded && QFileInfo(loaded->filePath()) == QFileInfo(file.fileName())
            && loaded->editor()->toPlainText() == QString::fromUtf8(text);
        if (opened) {
            capture(main, "workspace-nav", "从工作区文件树打开同路径的离线 SQL");
            opened = reviewWorkspaceNaming(main, *tree, *docs, index, directory, capture);
            if (docs->currentWidget() == loaded) emit docs->tabCloseRequested(docs->currentIndex());
        }
    }
    files->setRootPath(oldPath);
    tree->setRootIndex(oldRoot); navigation->setCurrentIndex(oldPage);
    if (oldDocument && docs->indexOf(oldDocument) >= 0) docs->setCurrentWidget(oldDocument);
    return opened;
}

template<class Capture, class Settle>
bool reviewStash(Capture capture, Settle settle) {
    QTemporaryDir directory;
    if (!directory.isValid()) return false;
    ConnectionProfile sample;
    sample.id = "catalog-stash"; sample.name = QStringLiteral("离线暂存示例");
    const QString body = "PACKAGE BODY EXAMPLE.REVIEW_API AS\n-- catalog offline fixture\nEND;";
    QString error;
    const QString path = PackageBodyBackups::save(sample, "EXAMPLE", "REVIEW_API", body,
        "stash", QUuid::createUuid().toString(QUuid::WithoutBraces), &error, directory.path());
    if (path.isEmpty()) return false;
    PackageBodyBackupsDialog dialog(nullptr, directory.path(), true, sample);
    dialog.show();
    auto* table = dialog.findChild<QTableWidget*>("packageBodyBackupTable");
    auto* source = dialog.findChild<SqlEditor*>("packageBodyBackupSource");
    auto* search = dialog.findChild<QLineEdit*>("packageBodyBackupSearch");
    if (!table || !source || !search) return false;
    QElapsedTimer wait; wait.start();
    while ((!table->isEnabled() || table->rowCount() == 0) && wait.elapsed() < 3000) settle();
    search->setText("REVIEW_API");
    if (table->rowCount() != 1) return false;
    table->selectRow(0);
    if (!source->isReadOnly() || !source->toPlainText().contains("catalog offline fixture")) return false;
    capture(dialog, "stage-bodies", "筛选暂存记录并核对完整离线源码");
    dialog.reject();
    return QFileInfo::exists(path);
}

template<class Capture, class Settle>
bool reviewLob(MainWindow& main, Capture capture, Settle settle) {
    auto* file = new ResultLobFileDialog("review.txt", nullptr, &main);
    QPointer<ResultLobFileDialog> guard(file);
    const QByteArray bytes("offline catalog text\n");
    file->show(); file->readBytes(bytes, false);
    auto* save = file->findChild<QPushButton*>("lobFileSave");
    auto* cancel = file->findChild<QPushButton*>("lobFileCancel");
    auto* summary = file->findChild<QLabel*>("lobFileSummary");
    QElapsedTimer wait; wait.start();
    while (guard && save && !save->isEnabled() && wait.elapsed() < 3000) settle();
    const bool ready = guard && save && save->isEnabled() && cancel && summary
        && summary->text().contains(QStringLiteral("%1 字节").arg(bytes.size()));
    if (ready) capture(*file, "lob-file", "已加载 CLOB 的 UTF-8 长度与另存前取消");
    if (guard && cancel) cancel->click();
    return ready && (!guard || !guard->isVisible());
}

template<class Capture, class Settle>
bool reviewObjects(Capture capture, Settle settle) {
    const ObjectKey key{"catalog-offline", "EXAMPLE", DatabaseObjectType::Table, "REVIEW_ORDERS"};
    ObjectDetailsWidget details(key);
    details.resize(1080, 720);
    details.show();
    settle();
    MetadataColumn id; id.name = "ORDER_ID"; id.dataType = "INT";
    MetadataColumn line = id; line.name = "LINE_NO";
    details.setColumns({id, line});
    details.setConstraints({}); details.setIndexes({}); details.setObjectComment({});
    details.setObjectDdl("CREATE TABLE EXAMPLE.REVIEW_ORDERS (ORDER_ID INT, LINE_NO INT)");
    auto* edit = details.findChild<QPushButton*>("tableEdit");
    auto* grid = details.findChild<QTableWidget*>("objectColumns");
    auto* save = details.findChild<QPushButton*>("tableSave");
    if (!edit || !edit->isEnabled() || !grid || !save) return failed("table: edit/column grid/save unavailable");
    edit->click();
    auto* comment = grid->item(0, 7);
    if (!comment || !(comment->flags() & Qt::ItemIsEditable)) return failed("table: comment cell is not editable");
    grid->setCurrentItem(comment);
    grid->editItem(comment);
    auto* inlineEditor = grid->findChild<QLineEdit*>();
    if (!inlineEditor) return failed("table: inline comment editor did not open");
    inlineEditor->setText("离线采购订单号");
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(inlineEditor, &enter);
    settle();
    if (!grid->item(0, 7) || grid->item(0, 7)->text() != QStringLiteral("离线采购订单号"))
        return failed("table: comment edit did not reach the model");
    capture(details, "column-comment", "表结构草稿中的订单号列注释");

    for (bool index : {true, false}) {
        auto* create = action(details, index ? QStringLiteral("创建索引…") : QStringLiteral("创建键约束…"));
        if (!create || !create->isEnabled()) return failed(index ? "table: create index action" : "table: create constraint action");
        const bool staged = modal([&] { create->trigger(); }, [&](QDialog& dialog) {
            auto* fields = qobject_cast<QFormLayout*>(dialog.layout());
            auto* columns = dialog.findChild<QListWidget*>();
            auto* type = dialog.findChild<QComboBox*>();
            auto* buttons = dialog.findChild<QDialogButtonBox*>();
            if (!fields || !columns || columns->count() != 2 || !type || !buttons)
                return failed("table: index/constraint editor controls or eligible column count");
            const auto field = [fields](int row) {
                auto* item = fields->itemAt(row, QFormLayout::FieldRole);
                return item ? qobject_cast<QLineEdit*>(item->widget()) : nullptr;
            };
            if (!field(0)) return failed("table: name field unavailable");
            field(0)->setText(index ? "IX_REVIEW_ORDER" : "FK_REVIEW_ORDER");
            columns->item(0)->setCheckState(Qt::Checked);
            if (index) columns->item(1)->setCheckState(Qt::Checked);
            else {
                if (!field(3) || !field(4) || !field(5)) return failed("table: missing foreign-key target fields");
                type->setCurrentIndex(2);
                field(3)->setText("EXAMPLE"); field(4)->setText("REVIEW_HEAD"); field(5)->setText("ORDER_ID");
            }
            capture(dialog, index ? "index-editor" : "constraint-editor",
                index ? "离线复合索引列顺序" : "外键草稿与引用表列");
            buttons->button(QDialogButtonBox::Ok)->click();
            return dialog.result() == QDialog::Accepted;
        });
        if (!staged) return failed(index ? "table: index draft was not accepted" : "table: constraint draft was not accepted");
    }
    const bool reviewed = modal([&] { save->click(); }, [&](QDialog& dialog) {
        auto* plan = dialog.findChild<SqlEditor*>();
        if (!plan || !plan->isReadOnly() || !plan->toPlainText().contains("IX_REVIEW_ORDER")
                || !plan->toPlainText().contains("FK_REVIEW_ORDER") || !plan->toPlainText().contains("REVIEW_HEAD")
                || !plan->toPlainText().contains(QStringLiteral("离线采购订单号")))
            return failed("table: migration preview omits draft index, foreign key, or column comment");
        capture(dialog, "structure-plan", "提交前核对索引、外键和列注释，返回编辑");
        return true;
    });
    if (!reviewed) return failed("table: save preview did not open or validate");
    if (!save->isEnabled() || details.isApplying()) return failed("table: rejecting preview did not restore editable draft");
    details.hide();

    ObjectKey viewKey = key; viewKey.type = DatabaseObjectType::View; viewKey.name = "REVIEW_V";
    ViewDocumentWidget view(viewKey);
    view.resize(1080, 720); view.show();
    const QString source = "CREATE OR REPLACE VIEW EXAMPLE.REVIEW_V AS\nSELECT 1 AS SAMPLE FROM DUAL";
    view.applySource({viewKey, source, false});
    auto* editView = button(view, "编辑");
    auto* compare = action(view, "比较本地与数据库");
    if (!editView || !editView->isEnabled()) return failed("view: edit button unavailable");
    if (!compare || !compare->isEnabled()) return failed("view: local comparison action unavailable");
    editView->click();
    if (view.editor()->isReadOnly()) return failed("view: source remains read-only after edit");
    const QString modified = QString(source).replace("SELECT 1", "SELECT 2");
    view.editor()->setPlainText(modified);
    const bool viewCompared = modal([&] { compare->trigger(); }, [&](QDialog& dialog) {
        auto* panes = dialog.findChild<QSplitter*>();
        if (!panes || panes->count() != 2) return failed("view: expected two comparison panes");
        auto* baseline = qobject_cast<SqlEditor*>(panes->widget(0));
        auto* draft = qobject_cast<SqlEditor*>(panes->widget(1));
        if (!baseline || baseline->toPlainText() != source) return failed("view: left pane does not contain database baseline");
        if (!draft || draft->toPlainText() != modified) return failed("view: right pane does not contain local draft");
        auto* next = button(dialog, QStringLiteral("下一处差异"));
        if (!next || !next->isEnabled()) return failed("view: difference navigation unavailable");
        next->click();
        if (baseline->textCursor().blockNumber() != 1 || draft->textCursor().blockNumber() != 1)
            return failed("view: next difference did not navigate both panes to changed SELECT");
        if (draft->extraSelections().isEmpty()) return failed("view: changed line has no highlight");
        capture(dialog, "view-compare", "离线数据库基线与修改后的视图定义");
        return true;
    });
    if (!viewCompared) return failed("view: comparison dialog did not open or validate");
    return (view.isModified() && view.editor()->toPlainText() == modified) || failed("view: closing comparison lost draft");
}

template<class Capture>
bool reviewEndpoints(Capture capture) {
    QTemporaryDir dir;
    if (!dir.isValid()) return false;
    ConnectionDialog connection(nullptr, dir.filePath("profiles.json"));
    connection.show();
    auto* type = connection.findChild<QComboBox*>("connectionType");
    auto* paste = connection.findChild<QPushButton*>("pasteConnectionEndpoints");
    auto* table = connection.findChild<QTableWidget*>("connectionEndpointTable");
    if (!type || !paste || !table) return false;
    type->setCurrentIndex(type->findData(int(ConnectionType::DmService)));
    const QString sample = "node-a.example:5236\nnode-b.example:5237";
    auto fill = [&](const QString& text, bool accept) {
        return modal([&] { paste->click(); }, [&](QDialog& dialog) {
            auto* input = dialog.findChild<QPlainTextEdit*>();
            auto* buttons = dialog.findChild<QDialogButtonBox*>();
            if (!input || !buttons) return false;
            input->setPlainText(text);
            if (accept) capture(dialog, "bulk-address", "两行离线节点地址");
            buttons->button(accept ? QDialogButtonBox::Ok : QDialogButtonBox::Cancel)->click();
            return true;
        });
    };
    if (!fill(sample, true) || !fill("discard.example:9999", false)) return false;
    auto* stored = connection.findChild<QPlainTextEdit*>("connectionEndpoints");
    if (!stored || stored->toPlainText() != sample || table->rowCount() != 2) return false;
    capture(connection, "bulk-address", "应用两项并取消第二次编辑后保留端点");
    return true;
}

} // namespace WorkbenchStateReview

template<class Capture, class Settle>
bool reviewWorkbenchStates(MainWindow& main, Capture capture, Settle settle) {
    using namespace WorkbenchStateReview;
    bool passed = true;
    const auto check = [&](bool result, const char* scenario) {
        if (!result) failed(scenario);
        passed &= result;
    };
    auto* docs = main.findChild<QTabWidget*>("documentTabs");
    auto* create = main.findChild<QAction*>("newSql");
    if (!docs || !create || !create->isEnabled()) return false;
    QWidget* previous = docs->currentWidget();
    create->trigger();
    auto* sql = qobject_cast<SqlDocumentWidget*>(docs->currentWidget());
    if (!sql || sql == previous) return false;
    UiAppearanceCatalogAccess::showcaseSql(*sql);
    sql->editor()->insertPlainText("-- 原生离线交互\n");
    const QString draft = sql->editor()->toPlainText();
    auto* dock = main.findChild<QDockWidget*>("navigationDock");
    if (!dock) return false;
    const bool wasVisible = dock->isVisible();
    dock->toggleViewAction()->trigger();
    settle();
    check(dock->isVisible() != wasVisible && docs->currentWidget() == sql, "navigation toggle");
    capture(main, "navigation", "切换导航停靠区时保留 SQL 草稿");
    dock->toggleViewAction()->trigger();

    auto* grid = sql->findChild<QTableView*>("queryResultTable1");
    auto* field = sql->findChild<QLineEdit*>("resultFindText");
    auto* columns = sql->findChild<QToolButton*>("resultColumnButton");
    if (!grid || !field || !columns || !columns->menu()) return false;
    sql->showFindReplace(true);
    field->setText("示例记录 07");
    emit field->returnPressed();
    check(grid->currentIndex().data(Qt::EditRole).toString() == field->text(), "result find selected cell");
    capture(main, "result-find", "结果内查找定位第七条离线记录");
    QMenu* columnMenu = columns->menu();
    columnMenu->popup(columns->mapToGlobal(QPoint(0, columns->height())));
    settle();
    auto* visibility = action(*columnMenu, "STATUS");
    if (!visibility) { columnMenu->hide(); return false; }
    visibility->trigger();
    check(grid->isColumnHidden(2) && grid->currentIndex().data(Qt::EditRole).toString() == field->text(),
        "column visibility preserves active result");
    capture(*columnMenu, "result-columns", "隐藏状态列并保留已定位单元格");
    visibility->trigger(); columnMenu->hide();

    auto* about = action(main, "关于小智达梦管理工具");
    check(about && modal([&] { about->trigger(); }, [&](QDialog& dialog) {
        auto* info = qobject_cast<QMessageBox*>(&dialog);
        if (!info || QCoreApplication::applicationVersion().isEmpty()
                || !info->informativeText().contains(QCoreApplication::applicationVersion())) return false;
        capture(dialog, "about", "帮助菜单中的当前运行版本");
        return true;
    }), "about version");
    auto* close = action(main, "关闭窗口(&W)");
    if (!close) return false;
    auto closeChoice = [&](bool discard) {
        return modal([&] { close->trigger(); }, [&](QDialog& dialog) {
            auto* box = qobject_cast<QMessageBox*>(&dialog);
            auto* cancel = dialog.findChild<QPushButton*>("cancelUnsavedChanges");
            auto* drop = dialog.findChild<QPushButton*>("discardUnsavedChanges");
            if (!box || !drop || !cancel || !dialog.findChild<QPushButton*>("saveUnsavedChanges")
                    || box->defaultButton() != cancel) return false;
            if (!discard) capture(dialog, "close-document", "关闭当前 SQL 草稿，默认取消");
            (discard ? drop : cancel)->click();
            return true;
        });
    };
    check(closeChoice(false) && docs->currentWidget() == sql && sql->isModified()
            && sql->editor()->toPlainText() == draft, "cancel returns to same draft");
    check(closeChoice(true) && docs->indexOf(sql) < 0, "discard closes only fixture");
    if (previous && docs->indexOf(previous) >= 0) docs->setCurrentWidget(previous);

    OperationLogRecord record;
    record.sql = "SELECT 'review history' FROM DUAL";
    record.source = "sql-window"; record.schema = "EXAMPLE";
    record.connectionName = QStringLiteral("离线历史样例");
    record.connectionId = "catalog-unavailable-profile";
    record.executedAt = QDateTime::currentDateTime();
    record.operation = "SELECT"; record.success = true; record.rows = 2;
    const bool inspected = UiAppearanceCatalogAccess::openHistorySample(main, record);
    auto* history = qobject_cast<SqlDocumentWidget*>(docs->currentWidget());
    auto* summary = history ? history->findChild<QPlainTextEdit*>("sqlOutput") : nullptr;
    if (inspected && history && history != previous && history->editor()->toPlainText() == record.sql
            && summary && summary->toPlainText().contains(record.connectionName)) {
        capture(main, "workbench-history", "从执行历史行重新打开 SQL 和历史执行摘要");
        close->trigger();
    } else check(false, "open execution history sample");
    if (previous && docs->indexOf(previous) >= 0) docs->setCurrentWidget(previous);

    StartupSplash splash(QCoreApplication::applicationVersion());
    splash.show(); splash.workspaceReady(&main);
    capture(splash, "startup", "工作台就绪，可关闭启动画面");
    auto* dismiss = splash.findChild<QPushButton*>("startupDismiss");
    if (!dismiss) return false;
    dismiss->click();
    check(!splash.isVisible() && main.isVisible(), "startup dismissal");

    ObjectDropProgressDialog progress(false, 3, &main);
    bool cancelRequested = false;
    progress.setCancelHandler([&] { cancelRequested = true; });
    progress.show(); progress.updateProgress("离线回执：第一个对象已完成", 1, 3);
    auto* stop = progress.findChild<QPushButton*>("objectDropCancelOrClose");
    if (!stop) return false;
    stop->click();
    check(cancelRequested && progress.isVisible() && !stop->isEnabled(), "drop waits for cancellation receipt");
    capture(progress, "drop-progress", "离线取消请求等待在途操作返回");
    progress.finish("离线回执：1 项成功，1 项失败，1 项未执行");
    capture(progress, "drop-progress", "离线分项回执后允许关闭");
    stop->click();
    check(!progress.isVisible(), "close completed progress");
    check(reviewEndpoints(capture), "bulk addresses apply and cancel");
    check(reviewObjects(capture, settle), "table structure and view comparison");
    check(reviewCompilation(capture, settle), "compiler diagnostic navigates to package body");
    check(reviewSequence(capture, settle), "sequence DDL comparison");
    check(reviewFileNavigation(main, capture, settle), "open SQL from workspace file tree");
    check(reviewStash(capture, settle), "filter and inspect saved fixture body");
    check(reviewLob(main, capture, settle), "loaded LOB preview and cancel");
    return passed;
}
