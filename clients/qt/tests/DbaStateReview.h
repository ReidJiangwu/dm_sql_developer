#pragma once

#include "../src/ui/DbaDocumentWidget.h"
#include "../src/data/DpiSession.h"
#include "../src/ui/MainWindow.h"
#include "../src/ui/SqlDocumentWidget.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QElapsedTimer>
#include <QFile>
#include <QGraphicsView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QPointer>
#include <QScopeGuard>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QUuid>

template<class Capture, class Settle>
bool reviewDbaStates(MainWindow& main, Capture&& capture, Settle&& settle) {
    using Request = DbaDocumentWidget::Request;
    const auto show = [&](DbaDocumentWidget& window) {
        window.profile_.id = QStringLiteral("offline-review");
        window.profile_.name = QStringLiteral("评审测试库（离线）");
        window.databaseIdentity_.instanceName = QStringLiteral("DEMO_TEST");
        window.databaseIdentity_.instanceMode = QStringLiteral("PRIMARY");
        window.databaseIdentity_.oguid = QStringLiteral("42");
        window.sessionGeneration_ = 1;
        window.handleState(SessionState::Connected, QStringLiteral("离线样例"));
        window.resize(1152, 760);
        window.show();
        settle();
    };
    const auto load = [](DbaDocumentWidget& window, Request type,
                         const QStringList& columns, const QVector<QStringList>& rows) {
        auto* result = window.managementAccumulator(type);
        result->begin(DbaManagement::displayLimit(window.managementQuery(type)));
        if (!result->append(columns, rows)) return false;
        window.commitManagementBatch(type);
        return window.managementTable(type)->rowCount() == rows.size();
    };
    ConnectionProfile source;
    source.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    source.name = QStringLiteral("评审测试库（离线）");
    const bool routePassed = UiAppearanceCatalogAccess::withDbaProfile(main, source, [&] {
        auto* tabs = main.findChild<QTabWidget*>("documentTabs");
        auto* menu = main.findChild<QMenu*>("dbaManagementMenu");
        auto* action = main.findChild<QAction*>("dbaManagementAction0");
        if (!tabs || !menu || !action || !menu->actions().contains(action)
                || !action->isEnabled() || action->text() != QStringLiteral("会话管理")) return false;
        QPointer<QWidget> previous = tabs->currentWidget();
        const int before = tabs->count();
        action->trigger();
        auto* window = qobject_cast<DbaDocumentWidget*>(tabs->currentWidget());
        if (!window || tabs->count() != before + 1 || window->kind() != DbaDocumentKind::Sessions) return false;
        auto cleanup = qScopeGuard([&] {
            while (tabs->count() > before) {
                QWidget* page = tabs->widget(tabs->count() - 1);
                tabs->removeTab(tabs->count() - 1);
                delete page;
            }
            if (previous && tabs->indexOf(previous) >= 0) tabs->setCurrentWidget(previous);
        });
        if (!QObject::disconnect(window, &DbaDocumentWidget::queryRequested,
                window->session_, &DpiSession::execute)) return false;
        window->sessionRefreshInterval_->setCurrentIndex(0);
        QObject fixture;
        quint64 epoch = 1;
        const QString blockerSql = QStringLiteral("UPDATE DEMO.INVENTORY SET QTY = 8 WHERE ITEM_ID = 42");
        const QString waiterSql = QStringLiteral("SELECT QTY FROM DEMO.INVENTORY WHERE ITEM_ID = 42 FOR UPDATE");
        QStringList requests;
        const auto fail = [&](const char* reason) {
            QTextStream(stderr) << "DBA route: " << reason << "; epoch=" << window->sessionGeneration_
                << " request=" << static_cast<int>(window->request_) << " rows=" << window->sessions_->rowCount()
                << " sessionsEpoch=" << window->sessionSource_.epoch << " lockEpoch=" << window->lockSource_.epoch
                << " requests=" << requests.size() << " fallback=" << requests.count(DbaDiagnostics::lockWaitsSql())
                << " open=" << window->openBlockerSql_->isEnabled() << " export=" << window->exportLockReport_->isEnabled()
                << " state=" << window->lockState_->text() << Qt::endl;
            return false;
        };
        const auto waitFor = [&](auto ready, const char* reason) {
            QElapsedTimer elapsed;
            elapsed.start();
            while (!ready() && elapsed.elapsed() < 5000) settle();
            return ready() || fail(reason);
        };
        QObject::connect(window, &DbaDocumentWidget::queryRequested, &fixture, [&](const QString& sql) {
            requests << sql;
            QueryBatch batch;
            batch.identity = {quint64(requests.size()), epoch, 0};
            batch.query = true;
            const bool sessions = sql == DbaDiagnostics::sessionsSql();
            const bool detail = sql == DbaDiagnostics::detailedLockWaitsSql();
            const bool success = sessions || (detail && epoch == 1);
            if (sessions) {
                batch.columns = {"SESS_ID", "SESS_SEQ", "USER_NAME", "STATE", "SQL_TEXT", "TRX_ID", "IS_SELF"};
                batch.rows = {{"101", "3", "SAMPLE_APP", "ACTIVE", blockerSql, "501", "0"}};
            } else if (success) {
                batch.columns = {"BLOCKER_SESS_ID", "BLOCKER_SESS_SEQ", "BLOCKER_TRX_ID", "BLOCKER_USER", "BLOCKER_SQL",
                    "WAITER_SESS_ID", "WAITER_SESS_SEQ", "WAITER_TRX_ID", "WAITER_USER", "WAITER_SQL",
                    "LOCK_SCHEMA_NAME", "LOCK_OBJECT_NAME", "TABLE_ID"};
                batch.rows = {{"101", "3", "501", "SAMPLE_APP", blockerSql, "102", "7", "502", "SAMPLE_BATCH",
                    waiterSql, "DEMO", "INVENTORY", "1008"}};
            }
            if (success) emit window->session_->batchReady(batch);
            emit window->session_->executionFinished(sql, "SELECT", 1, batch.rows.size(), success,
                success ? 0 : -1, success ? QString() : QStringLiteral("样例权限不足"), false,
                batch.identity.executionId, epoch);
        }, Qt::QueuedConnection);
        const auto connectFixture = [&](const ConnectionProfile& profile, const QString& instance) {
            ObservedDatabaseIdentity identity;
            identity.instanceName = instance;
            emit window->session_->sessionEpochChanged(epoch);
            emit window->session_->stateChanged(SessionState::Connected, QStringLiteral("离线样例"));
            emit window->session_->connected(profile);
            emit window->session_->activeEndpointChanged({}, identity);
            return waitFor([&] {
                return !window->isBusy() && window->sessionSource_.epoch == epoch
                    && window->sessionSource_.profileId == profile.id && window->databaseIdentity_.instanceName == instance
                    && window->sessions_->rowCount() == 1;
            }, "session snapshot for new instance did not finish");
        };
        if (!connectFixture(source, "DEMO_TEST")) return false;
        if (!window->context_->text().contains(source.name)
                || !window->context_->text().contains(QStringLiteral("DEMO_TEST"))) {
            QTextStream(stderr) << "DBA header did not identify the connected instance\n";
            return false;
        }
        if (!window->openSessionLocks_->isVisible()) return fail("session locks entry is hidden");
        window->sessions_->selectRow(0);
        capture(main, "dba-0", "工具菜单进入会话管理并选中会话 101");
        window->openSessionLocks_->click();
        if (!waitFor([&] {
                return !window->isBusy() && window->locks_->isVisible() && window->lockSource_.epoch == epoch
                    && window->lockDetails_->toPlainText().contains(blockerSql)
                    && window->lockDetails_->toPlainText().contains(waiterSql);
            }, "lock details did not receive both SQL texts")) return false;
        auto* graph = window->findChild<QGraphicsView*>(QStringLiteral("lockWaitGraph"));
        if (!graph || !graph->isVisible() || graph->transform().m11() < 0.8) {
            QTextStream(stderr) << "Two-session lock graph is unreadable at 1280x800; zoom="
                                << (graph ? graph->transform().m11() : 0.0) << '\n';
            return false;
        }
        capture(main, "dba-1", "会话页进入锁等待，查看关系图和双方 SQL");
        const auto openAndReturn = [&](QPushButton* button, const QString& expected, const QString& label) {
            const int count = tabs->count();
            button->click();
            settle();
            auto* document = qobject_cast<SqlDocumentWidget*>(tabs->currentWidget());
            if (!document || tabs->count() != count + 1 || document->editor()->toPlainText() != expected
                    || document->connectionProfileId() != source.id || document->isConnected())
                return fail("opened SQL document lost its text, profile, or offline state");
            capture(main, "sql", label);
            tabs->setCurrentWidget(window);
            settle();
            return (tabs->currentWidget() == window && window->locks_->isVisible()
                && window->selectedLockRecord() && window->selectedLockRecord()->blockerSessionId == 101)
                || fail("returning from SQL lost the selected lock relationship");
        };
        if (!openAndReturn(window->openBlockerSql_, blockerSql, "锁等待打开阻塞方 SQL，新窗口绑定快照配置")
                || !openAndReturn(window->openWaiterSql_, waiterSql, "返回锁等待后打开等待方 SQL")) return false;
        const QByteArray original = window->lockReport().toUtf8();
        ConnectionProfile other;
        other.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        other.name = QStringLiteral("另一评审库（离线）");
        ++epoch;
        if (!connectFixture(other, "DEMO_OTHER")) return false;
        if (!window->refreshLocks_->isEnabled()) return fail("target lock refresh is disabled after session receipt");
        const auto fallbacks = requests.count(DbaDiagnostics::lockWaitsSql());
        window->refreshLocks_->click();
        if (!waitFor([&] {
                return !window->isBusy() && requests.count(DbaDiagnostics::lockWaitsSql()) > fallbacks
                    && window->lockState_->text().contains(other.name)
                    && window->lockState_->text().contains(QStringLiteral("样例权限不足"));
            }, "target compatibility query or its final failure receipt is missing")) return false;
        if (window->openBlockerSql_->isEnabled()) return fail("previous source SQL is still actionable");
        if (!window->exportLockReport_->isEnabled()) return fail("previous report cannot be exported");
        if (window->lockReport().toUtf8() != original) return fail("target failure changed the previous snapshot report");
        capture(main, "dba-1", "目标库采集失败，保留原实例快照和采样时间");
        QTemporaryDir dir;
        QString error;
        const QString path = dir.filePath(QStringLiteral("锁快照.txt"));
        if (!dir.isValid() || !window->saveLockReport(path, original, error)) return false;
        QFile readback(path);
        if (!readback.open(QIODevice::ReadOnly)) return false;
        const QByteArray bytes = readback.readAll();
        return bytes == original && bytes.contains(source.name.toUtf8()) && bytes.contains("DEMO_TEST")
            && bytes.contains(blockerSql.toUtf8()) && bytes.contains(waiterSql.toUtf8())
            && !bytes.contains(other.name.toUtf8());
    });
    if (!routePassed) return false;
    {
        DbaDocumentWidget parameters(DbaDocumentKind::Parameters, 2);
        show(parameters);
        const QString name = QStringLiteral("ENABLE_DDL_ANY_PRIV");
        DbaManagementResult fixture;
        fixture.columns = {"PARA_NAME", "PARA_VALUE", "FILE_VALUE", "SESS_VALUE", "PARA_TYPE", "MIN_VALUE", "MAX_VALUE"};
        fixture.rows = {{name, "0", "0", "0", "SYS", "0", "1"}};
        parameters.populateEnvironment(fixture);
        int row = -1;
        for (int i = 0; i < parameters.commonParameters_->rowCount(); ++i) {
            auto* cell = parameters.commonParameters_->item(i, 2);
            if (cell && cell->text() == name) { row = i; break; }
        }
        if (row < 0) return false;
        const auto dialogState = [&](const QString& objectName, const QString& page, const QString& state,
                                     auto open, auto check) {
            bool captured = false;
            QTimer inspect;
            inspect.setSingleShot(true);
            QObject::connect(&inspect, &QTimer::timeout, &parameters, [&] {
                auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (!dialog) dialog = parameters.findChild<QDialog*>(objectName);
                if (!dialog) return;
                if (dialog->objectName() == objectName && check(*dialog)) {
                    settle();
                    capture(*dialog, page, state);
                    captured = true;
                }
                dialog->reject();
            });
            inspect.start(0);
            open();
            return captured && parameters.request_ == Request::None && parameters.pendingParameterName_.isEmpty();
        };
        if (!dialogState("parameterDetailsDialog", "parameter-help", "现值、作用范围与查询模板",
                [&] { parameters.showEnvironmentDetails(parameters.commonParameters_, row); },
                [&](QDialog& dialog) { return dialog.windowTitle().contains(name); })) return false;
        if (!dialogState("environmentParameterEditor", "parameter-edit", "离线预览参数修改并取消",
                [&] { parameters.editEnvironmentParameter(name); }, [&](QDialog& dialog) {
                    auto* choices = dialog.findChild<QComboBox*>("parameterValueChoices");
                    auto* preview = dialog.findChild<QPlainTextEdit*>("parameterChangePreview");
                    auto* apply = dialog.findChild<QPushButton*>("applyEnvironmentParameter");
                    if (!choices || !preview || !apply) return false;
                    choices->setCurrentIndex(choices->findData(QStringLiteral("1")));
                    return apply->isEnabled() && preview->toPlainText().contains(name);
                })) return false;
    }
    {
        DbaDocumentWidget storage(DbaDocumentKind::Tablespaces, 3);
        show(storage);
        if (!load(storage, Request::Tablespaces, {"TABLESPACE_NAME", "FILE_NUM", "ALLOCATED_BYTES"},
                  {{"ERP_DATA", "1", "104857600"}, {"ERP_INDEX", "1", "52428800"}})
            || !load(storage, Request::DataFiles, {"TABLESPACE_NAME", "FILE_ID", "PATH", "TOTAL_BYTES"},
                     {{"ERP_DATA", "0", "/demo/erp_data.dbf", "104857600"},
                      {"ERP_INDEX", "1", "/demo/erp_index.dbf", "52428800"}})) return false;
        storage.tablespaceFilter_->setText(QStringLiteral("ERP_DATA"));
        const auto visibleName = [](QTableWidget* table) {
            QStringList names;
            for (int row = 0; row < table->rowCount(); ++row)
                if (!table->isRowHidden(row)) names << table->item(row, 0)->text();
            return names;
        };
        if (visibleName(storage.tablespaces_) != QStringList{"ERP_DATA"}
                || visibleName(storage.dataFiles_) != QStringList{"ERP_DATA"}) return false;
        capture(storage, "dba-3", "按表空间名称同时筛选容量和数据文件");
    }
    const auto job = [&](DbaDocumentKind kind, Request type, const QStringList& columns,
                         const QStringList& values, const QString& page, const QString& state) {
        DbaDocumentWidget window(kind, 4);
        show(window);
        if (!load(window, type, columns, {values})) return false;
        window.jobsFilter_->setText(QStringLiteral("NIGHTLY_SYNC"));
        auto* table = window.managementTable(type);
        if (!table->isVisible() || table->isRowHidden(0)) return false;
        capture(window, page, state);
        return true;
    };
    return job(DbaDocumentKind::Jobs, Request::Jobs, {"ID", "NAME", "ENABLE_CODE", "USERNAME"},
               {"71", "NIGHTLY_SYNC", "1", "DEMO"}, "dba-6", "作业 71 的只读列表")
        && job(DbaDocumentKind::JobSchedules, Request::JobSchedules, {"ID", "NAME", "JOBID", "STARTTIME"},
               {"3", "NIGHTLY_SYNC_PLAN", "71", "02:00:00"}, "dba-7", "独立计划窗口：按 JOBID 对照作业")
        && job(DbaDocumentKind::JobHistory, Request::JobHistory, {"EXEC_ID", "NAME", "JOBID", "START_TIME", "ERROR_CODE"},
               {"105", "NIGHTLY_SYNC", "71", "2026-12-01 02:00:00", "0"}, "dba-8", "独立历史窗口：按 JOBID 对照执行记录");
}
