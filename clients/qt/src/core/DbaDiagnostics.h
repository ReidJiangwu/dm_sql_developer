#pragma once

#include <QHash>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QVector>

struct LockWaitEdge {
    qint64 blockerSessionId = 0;
    qint64 waiterSessionId = 0;
};

enum class LockObjectConfidence {
    Unknown,
    Candidate,
    Related,
    Confirmed,
};

struct SqlOperationInfo {
    QString category;
    QString operation;
    QString schema;
    QString objectName;
    QString secondaryObject;
    QString summary;
    bool directEvidence = false;
};

struct LockWaitRecord {
    qint64 blockerSessionId = 0;
    qint64 blockerSessionSeq = 0;
    qint64 blockerTransactionId = 0;
    QString blockerUser;
    QString blockerState;
    QString blockerApplication;
    QString blockerIp;
    QString blockerHost;
    QString blockerSql;
    bool blockerIsSelf = false;
    qint64 waiterSessionId = 0;
    qint64 waiterSessionSeq = 0;
    qint64 waiterTransactionId = 0;
    QString waiterUser;
    QString waiterState;
    QString waiterApplication;
    QString waiterIp;
    QString waiterHost;
    QString waiterSql;
    bool waiterIsSelf = false;
    QString lockType;
    QString lockMode;
    qint64 tableId = 0;
    QString objectSchema;
    QString objectName;
    SqlOperationInfo blockerOperation;
    SqlOperationInfo waiterOperation;
    LockObjectConfidence objectConfidence = LockObjectConfidence::Unknown;
};

struct LockTopologySummary {
    int relationCount = 0;
    int sessionCount = 0;
    int rootBlockerCount = 0;
    int maximumDepth = 0;
    bool cycle = false;
};

class DbaDiagnostics final {
public:
    static constexpr int kMaximumSamples = 120;

    [[nodiscard]] static QString sessionsSql();
    [[nodiscard]] static QString lockWaitsSql();
    [[nodiscard]] static QString detailedLockWaitsSql();
    [[nodiscard]] static QString sessionCountsSql();
    [[nodiscard]] static QString slowSqlHistorySql();
    [[nodiscard]] static QString activeSqlFallback();
    [[nodiscard]] static QString fullSessionSql(qint64 sessionId, qint64 sessionSeq);
    [[nodiscard]] static QString validateSessionSql(qint64 sessionId, qint64 sessionSeq);
    [[nodiscard]] static QString verifyClosedSessionSql(qint64 sessionId);
    [[nodiscard]] static QString closeVerificationMessage(qint64 sessionId,
        qint64 expectedSessionSeq, bool sessionIdExists, qint64 observedSessionSeq);
    [[nodiscard]] static bool appendSessionSnapshotBatch(
        QStringList& accumulatedColumns, QVector<QStringList>& accumulatedRows,
        const QStringList& columns, const QVector<QStringList>& rows);
    [[nodiscard]] static QString validateBlockingSessionSql(qint64 sessionId,
        qint64 sessionSeq, qint64 blockerTransactionId, qint64 waiterTransactionId);
    [[nodiscard]] static QString validateWaitingSessionSql(qint64 sessionId,
        qint64 sessionSeq, qint64 blockerTransactionId, qint64 waiterTransactionId);
    [[nodiscard]] static QString cancelSessionOperationSql(qint64 sessionId);
    [[nodiscard]] static inline QString closeSessionSql(qint64 sessionId) {
        return sessionId > 0
            ? QStringLiteral("CALL SP_CLOSE_SESSION(%1)").arg(sessionId) : QString();
    }
    [[nodiscard]] static bool isGzydDmToolsApplication(const QString& applicationName);
    [[nodiscard]] static bool isLockConflictError(const QString& message);
    [[nodiscard]] static QString normalizeClientIp(const QString& address);
    [[nodiscard]] static bool hasTransaction(const QString& transactionId);
    [[nodiscard]] static QString sessionRisk(const QString& state,
        const QString& transactionId, bool managementSession);
    [[nodiscard]] static QString sessionRiskDiagnosis(const QString& state,
        const QString& transactionId, qint64 durationSeconds, bool managementSession);
    [[nodiscard]] static inline QStringList extractTargetObjectPrefixes(
            const QString& sql, const QString& fallbackObjectName = {}) {
        QStringList prefixes;
        auto addName = [&prefixes](QString raw) {
            raw = raw.trimmed();
            raw.remove(QLatin1Char('"'));
            const int dot = raw.lastIndexOf(QLatin1Char('.'));
            if (dot >= 0) raw = raw.mid(dot + 1);
            raw = raw.trimmed().toUpper();
            if (raw.size() < 3) return;
            QString core = raw;
            for (const QString& suffix : {QStringLiteral("_API"), QStringLiteral("_RPI"),
                    QStringLiteral("_TAB"), QStringLiteral("_SYS"), QStringLiteral("_SVC")}) {
                if (core.size() > suffix.size() + 2 && core.endsWith(suffix)) {
                    core.chop(suffix.size());
                    break;
                }
            }
            if (!prefixes.contains(core)) prefixes.append(core);
            if (core != raw && !prefixes.contains(raw)) prefixes.append(raw);
        };
        static const QRegularExpression targetPattern(
            QStringLiteral("\\b(?:PACKAGE\\s+BODY|PACKAGE|VIEW|PROCEDURE|FUNCTION|TRIGGER)\\s+"
                           "((?:\"[A-Za-z0-9_$#]+\"|[A-Za-z_][A-Za-z0-9_$#]*)"
                           "(?:\\s*\\.\\s*(?:\"[A-Za-z0-9_$#]+\"|[A-Za-z_][A-Za-z0-9_$#]*))?)"),
            QRegularExpression::CaseInsensitiveOption);
        auto matches = targetPattern.globalMatch(sql);
        while (matches.hasNext() && prefixes.size() < 8) {
            addName(matches.next().captured(1));
        }
        if (!fallbackObjectName.trimmed().isEmpty()) addName(fallbackObjectName);
        return prefixes;
    }
    [[nodiscard]] static inline QString blockingSessionsForObjectsSql(
            const QStringList& prefixes, int minActiveSeconds = 10) {
        QStringList likeClauses;
        for (const QString& raw : prefixes) {
            QString cleaned = raw.trimmed().toUpper();
            cleaned.replace(QLatin1Char('\''), QStringLiteral("''"));
            if (cleaned.size() < 3) continue;
            likeClauses.append(QStringLiteral("UPPER(S.SQL_TEXT) LIKE '%%1%'").arg(cleaned));
            if (likeClauses.size() >= 8) break;
        }
        if (likeClauses.isEmpty()) return {};
        return QStringLiteral(
            "SELECT TOP 20 S.SESS_ID, S.USER_NAME, S.CLNT_IP, "
            "NVL(S.APPNAME, '中间件/未知应用') AS APPNAME, S.STATE, "
            "DATEDIFF(SS, S.LAST_RECV_TIME, SYSDATE) AS DURATION_SEC, S.SQL_TEXT "
            "FROM V$SESSIONS S "
            "LEFT JOIN V$TRX T ON S.TRX_ID = T.ID "
            "WHERE S.SESS_ID <> SESSID() "
            "AND NVL(S.APPNAME, 'NULL') NOT IN ('manager.exe', 'GzydDmTools.exe', 'GzydDmTools/session') "
            "AND ((S.STATE = 'ACTIVE' AND DATEDIFF(SS, S.LAST_RECV_TIME, SYSDATE) > %1) "
            "OR T.STATUS = 'ACTIVE') "
            "AND (%2) "
            "ORDER BY CASE WHEN S.STATE = 'ACTIVE' THEN 0 ELSE 1 END, S.LAST_RECV_TIME ASC")
            .arg(qMax(1, minActiveSeconds))
            .arg(likeClauses.join(QStringLiteral(" OR ")));
    }
    [[nodiscard]] static QString sessionSnapshotSignature(const QString& state,
        const QString& transactionId, const QString& sql);
    [[nodiscard]] static QString sessionSnapshotChange(
        const QString& previousSignature, const QString& currentSignature,
        bool previousSnapshotAvailable);
    [[nodiscard]] static bool containsCycle(const QVector<LockWaitEdge>& edges);
    [[nodiscard]] static QVector<qint64> lockSessionIds(const QVector<LockWaitEdge>& edges);
    [[nodiscard]] static SqlOperationInfo analyzeSqlOperation(
        const QString& sql, const QString& defaultSchema = {});
    [[nodiscard]] static LockObjectConfidence objectConfidence(
        const SqlOperationInfo& waiterOperation, const QString& objectSchema,
        const QString& objectName, qint64 tableId);
    [[nodiscard]] static QString confidenceLabel(LockObjectConfidence confidence);
    [[nodiscard]] static QVector<LockWaitRecord> lockWaitRecords(
        const QStringList& columns, const QVector<QStringList>& rows,
        const QString& defaultSchema = {});
    [[nodiscard]] static QVector<LockWaitEdge> lockEdges(
        const QVector<LockWaitRecord>& records);
    [[nodiscard]] static LockTopologySummary topologySummary(
        const QVector<LockWaitRecord>& records);
    [[nodiscard]] static QHash<qint64, int> nodeDepths(
        const QVector<LockWaitRecord>& records);
};
