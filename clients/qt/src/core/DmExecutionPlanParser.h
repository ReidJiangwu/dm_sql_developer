#pragma once

#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QVector>

namespace DmExecutionPlan {

struct PlanNode {
    int lineNumber = 0;
    int depth = 0;
    QString name;
    QString extraInfo;
    QString cost;
    QString rows;
    QString bytes;
    QString description;
    QString rawLine;
};

inline QString stripLeadingCommentsAndSpace(const QString& sql) {
    int i = 0;
    const int n = static_cast<int>(sql.size());
    while (i < n) {
        while (i < n && sql.at(i).isSpace()) ++i;
        if (i + 1 < n && sql.at(i) == QLatin1Char('-') && sql.at(i + 1) == QLatin1Char('-')) {
            i += 2;
            while (i < n && sql.at(i) != QLatin1Char('\n')) ++i;
            continue;
        }
        if (i + 1 < n && sql.at(i) == QLatin1Char('/') && sql.at(i + 1) == QLatin1Char('*')) {
            const int end = sql.indexOf(QStringLiteral("*/"), i + 2);
            if (end < 0) return {};
            i = end + 2;
            continue;
        }
        break;
    }
    return sql.mid(i);
}

inline bool isExplainStatement(const QString& sql) {
    const QString trimmed = stripLeadingCommentsAndSpace(sql);
    if (!trimmed.startsWith(QStringLiteral("EXPLAIN"), Qt::CaseInsensitive)) return false;
    return trimmed.size() == 7 || trimmed.at(7).isSpace();
}

inline QString operatorDescription(const QString& opName, const QString& extraInfo) {
    const QString op = opName.trimmed().toUpper();
    if (op == QStringLiteral("NSET2") || op == QStringLiteral("NSET")) return QStringLiteral("RESULT SET");
    if (op == QStringLiteral("PIPE2") || op == QStringLiteral("PIPE")) return QStringLiteral("PIPE");
    if (op == QStringLiteral("PRJT2") || op == QStringLiteral("PRJT")) return QStringLiteral("PROJECT OPERATION");
    if (op == QStringLiteral("SLCT2") || op == QStringLiteral("SLCT")) return QStringLiteral("SELECT");
    if (op == QStringLiteral("SPL2") || op == QStringLiteral("SPL")) return QStringLiteral("DATA SET SPOOLING");
    if (op == QStringLiteral("BLKUP2") || op == QStringLiteral("BLKUP")) return QStringLiteral("INDEX RECORD SCAN");
    if (op == QStringLiteral("SSEK2") || op == QStringLiteral("SSEK")) {
        if (extraInfo.contains(QStringLiteral("DESC"), Qt::CaseInsensitive)) {
            return QStringLiteral("INDEX XDESC SCAN");
        }
        return QStringLiteral("INDEX SCAN");
    }
    if (op == QStringLiteral("SSCN") || op == QStringLiteral("SSCN2")) return QStringLiteral("INDEX FULL SCAN");
    if (op == QStringLiteral("CSCN2") || op == QStringLiteral("CSCN")) return QStringLiteral("CLUSTER INDEX FULL SCAN");
    if (op == QStringLiteral("CSEK2") || op == QStringLiteral("CSEK")) return QStringLiteral("CLUSTER INDEX SCAN");
    if (op == QStringLiteral("SORT3") || op == QStringLiteral("SORT")) return QStringLiteral("SORT");
    if (op == QStringLiteral("TOPN2") || op == QStringLiteral("TOPN")) return QStringLiteral("TOP N SORT");
    if (op == QStringLiteral("HAGR2") || op == QStringLiteral("HAGR")) return QStringLiteral("HASH GROUP BY");
    if (op == QStringLiteral("SAGR2") || op == QStringLiteral("SAGR")) return QStringLiteral("SORT GROUP BY");
    if (op == QStringLiteral("FAGR2") || op == QStringLiteral("FAGR")) return QStringLiteral("FAST AGGREGATE");
    if (op == QStringLiteral("AAGR2") || op == QStringLiteral("AAGR")) return QStringLiteral("SIMPLE AGGREGATE");
    if (op == QStringLiteral("DISTINCT")) return QStringLiteral("DISTINCT");
    if (op.contains(QStringLiteral("JOIN"))) return op;
    if (op.contains(QStringLiteral("UNION"))) return op;
    if (op == QStringLiteral("INDEX PIPE")) return QStringLiteral("INDEX PIPE");
    return op;
}

inline QVector<PlanNode> parseLines(const QStringList& inputLines) {
    QStringList expanded;
    for (const QString& entry : inputLines) {
        const QStringList parts = entry.split(QLatin1Char('\n'));
        for (const QString& part : parts) {
            if (!part.trimmed().isEmpty()) expanded.append(part);
        }
    }
    // The plan can include a sequence number before the indentation.
    static const QRegularExpression dmLine(QStringLiteral(
        "^(?:[ \\t]*(\\d+))?([ \\t]*)#([^:\\r\\n]+?)(?::\\s*\\[\\s*([^,\\]]+?)\\s*,\\s*([^,\\]]+?)\\s*,\\s*([^\\]]+?)\\s*\\])?"
        "(?:\\s*;\\s*(.*))?$"));
    QVector<PlanNode> nodes;
    QVector<int> indentLevels;
    for (const QString& raw : expanded) {
        const QRegularExpressionMatch match = dmLine.match(raw);
        if (!match.hasMatch()) continue;
        PlanNode node;
        node.lineNumber = match.captured(1).toInt();
        const int indent = static_cast<int>(match.captured(2).size());
        while (!indentLevels.isEmpty() && indentLevels.last() >= indent) {
            indentLevels.removeLast();
        }
        node.depth = static_cast<int>(indentLevels.size());
        indentLevels.append(indent);
        node.name = match.captured(3).trimmed();
        node.cost = match.captured(4).trimmed();
        node.rows = match.captured(5).trimmed();
        node.bytes = match.captured(6).trimmed();
        node.extraInfo = match.captured(7).trimmed();
        node.description = operatorDescription(node.name, node.extraInfo);
        node.rawLine = raw;
        nodes.append(std::move(node));
    }
    return nodes;
}

} // namespace DmExecutionPlan
