#include "DmdbgProtocol.h"
#include "SqlStatementParser.h"
#include "../data/DatabaseTextDecoder.h"

#include <QRegularExpression>
#include <algorithm>
#include <stdexcept>

namespace {

QString validatedName(const QString& value, const char* message) {
    const QString trimmed = value.trimmed();
    static const QRegularExpression namePattern(
        QStringLiteral(R"(^[A-Za-z_][A-Za-z0-9_$#]*(?:\.[A-Za-z_][A-Za-z0-9_$#]*)*$)"));
    if (!namePattern.match(trimmed).hasMatch()) {
        throw std::invalid_argument(message);
    }
    return trimmed;
}

QString withoutReplyPrompt(QString reply) {
    reply = reply.trimmed();
    if (reply.endsWith(QStringLiteral("DBG>"))) reply.chop(4);
    return reply.trimmed();
}

QString replyTail(const QString& response) {
    const auto reply = withoutReplyPrompt(response);
    const auto lineStart = std::max(reply.lastIndexOf(QLatin1Char('\r')),
                                    reply.lastIndexOf(QLatin1Char('\n'))) + 1;
    return reply.mid(lineStart).trimmed();
}

DmdbgFrameInfo parsePauseLine(const QString& line) {
    static const QRegularExpression location(QStringLiteral(
        R"(^(?:Breakpoint[ \t]+[1-9]\d*[ \t]*,?[ \t]*)?(?:([@A-Za-z_][A-Za-z0-9_$#.@]*)[ \t]+)?line[ \t]*:[ \t]*([1-9]\d*)[ \t]*(?:@\{(.*)\})?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = location.match(line);
    DmdbgFrameInfo result;
    result.line = match.captured(2).toInt();
    if (result.line <= 0) return result;
    const QString qualified = match.captured(1);
    const auto dot = qualified.indexOf(QLatin1Char('.'));
    result.schema = dot > 0 ? qualified.left(dot) : QString();
    result.method = dot > 0 ? qualified.mid(dot + 1) : qualified;
    result.sourceText = match.captured(3).trimmed();
    return result;
}

DmdbgRuntimeState executionTailState(const QString& tail) {
    if (parsePauseLine(tail).line > 0) return DmdbgRuntimeState::Debugging;
    static const QRegularExpression finished(QStringLiteral(
        R"(^(?:\d+[ \t]+rows?[ \t]+affected|execut(?:ion|e)[ \t]+finished|执行结束|执行完成)[.!。]?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    return finished.match(tail).hasMatch() ? DmdbgRuntimeState::Finished : DmdbgRuntimeState::Unknown;
}

bool isExecutionStateRejection(const QString& tail) {
    static const QRegularExpression databaseError(QStringLiteral(R"(^\[-\d+\](?:[ \t]*[：:].*|[ \t]+.*)?\z)"));
    return tail.compare(QStringLiteral("The program is already running."), Qt::CaseInsensitive) == 0
        || tail.compare(QStringLiteral("The program is not running."), Qt::CaseInsensitive) == 0
        || tail.compare(QStringLiteral("Please input the debug statement."), Qt::CaseInsensitive) == 0
        || databaseError.match(tail).hasMatch();
}

const QRegularExpression& stackFramePattern() {
    static const QRegularExpression frame(QStringLiteral(
        R"(^#(\d+)[ \t]+([^\s(]+)(\([^\r\n]*\))?[ \t]+line[ \t]*:[ \t]*(\d+)(?:[ \t]*@\{(.*)\})?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    return frame;
}

bool declaresCommand(const QString& help, const QString& command) {
    const QRegularExpression expression(
        QStringLiteral(R"((?:^|\n)[ \t]*([A-Z]+)(?:\[([A-Z]+)\])?(?=\s|\||$))"),
        QRegularExpression::CaseInsensitiveOption);
    auto matches = expression.globalMatch(help);
    while (matches.hasNext()) {
        const auto match = matches.next();
        const QString shortName = match.captured(1);
        const QString fullName = shortName + match.captured(2);
        if (shortName.compare(command, Qt::CaseInsensitive) == 0
                || fullName.compare(command, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}

}  // namespace

bool DmdbgProtocol::isPrompt(const QByteArray& output) {
    static const QRegularExpression prompt(
        QStringLiteral(R"((?:^|[\r\n])[ \t]*DBG>[ \t\r\n]*\z)"));
    // Inspect only the tail; a clipped line must not become a new line start.
    const QByteArray tail = output.size() > 256
        ? QByteArrayLiteral("x") + output.right(256) : output;
    return prompt.match(QString::fromUtf8(tail)).hasMatch();
}

qsizetype DmdbgProtocol::breakpointListHeader(const QByteArray& output, qsizetype from) {
    if (from < 0 || from >= output.size()) return -1;
    static const QRegularExpression header(QStringLiteral(
        R"((?:^|[\r\n])[ \t]*(?:DBG>[ \t]*)?Num[ \t]+Schema[ \t]+Package[ \t]+Method[ \t]+What[ \t]*(?=[\r\n]))"),
        QRegularExpression::CaseInsensitiveOption);
    // INFO B headings are ASCII. Latin-1 keeps the match position a byte offset
    // even when the surrounding transcript was emitted in GBK or UTF-8.
    const auto match = header.match(QString::fromLatin1(output.constData() + from, output.size() - from));
    return match.hasMatch() ? from + match.capturedStart() : -1;
}

bool DmdbgProtocol::isPasswordPrompt(const QByteArray& output) {
    return output.right(256).trimmed().toLower().endsWith("password:");
}

bool DmdbgProtocol::hasSqlDiagnostic(const QByteArray& output) {
    static const QRegularExpression diagnostic(QStringLiteral(
        R"((?:^|[\r\n])[ \t]*(?:DBG>[ \t]*)?(?:\[-\d+\]|[^\r\n]*\.error code\s*=\s*-\d+))"),
        QRegularExpression::CaseInsensitiveOption);
    return diagnostic.match(QString::fromLatin1(output)).hasMatch();
}

bool DmdbgProtocol::hasCommandPrompt(const QString& command, const QByteArray& output) {
    if (isPrompt(output)) return true;
    const auto end = output.trimmed();
    if (!end.endsWith("DBG>")) return false;
    // A joined prompt is only valid after a known terminal line for this command.
    const auto lineStart = std::max(end.lastIndexOf('\r'), end.lastIndexOf('\n')) + 1;
    const auto tail = replyTail(reid::data::decodeDatabaseText(end.sliced(lineStart)));
    static const QRegularExpression breakpointAck(QStringLiteral(
        R"(^Breakpoint[ \t]+[1-9]\d*[ \t]+at[ \t]+[@A-Za-z_][A-Za-z0-9_$#.@]*,[ \t]+line[ \t]*:?[ \t]*[1-9]\d*[ \t]*(?:@\{.*\})?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression breakpointRow(QStringLiteral(
        R"(^[1-9]\d*[ \t]+\S+[ \t]+\S+[ \t]+\S+[ \t]+line[ \t]*:?[ \t]*[1-9]\d*[ \t]*(?:@\{.*\})?\z)"),
        QRegularExpression::CaseInsensitiveOption);
    if (command == QStringLiteral("B"))
        return breakpointAck.match(tail).hasMatch()
            || tail.compare(QStringLiteral("Breakpoint make on future load method."), Qt::CaseInsensitive) == 0;
    if (command == QStringLiteral("INFO B")) return breakpointRow.match(tail).hasMatch();
    if (command == QStringLiteral("BT") || command == QStringLiteral("UP") || command == QStringLiteral("DOWN"))
        return stackFramePattern().match(tail).hasMatch();
    if (command == QStringLiteral("RUN") || command == QStringLiteral("CONTINUE")
            || command == QStringLiteral("NEXT") || command == QStringLiteral("S")
            || command == QStringLiteral("FINISH"))
        return executionTailState(tail) != DmdbgRuntimeState::Unknown || isExecutionStateRejection(tail);
    return false;
}

bool DmdbgProtocol::requiresDebugStatement(const QByteArray& output) {
    static const QRegularExpression missing(QStringLiteral(
        R"((?:^|[\r\n])[ \t]*(?:DBG>[ \t]*)?Please input the debug statement\.[ \t]*(?=[\r\n]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    return missing.match(QString::fromLatin1(output)).hasMatch();
}

bool DmdbgProtocol::isRejectedResponse(const QByteArray& output, bool breakpointCommand) {
    static const QRegularExpression noBreakpoint(QStringLiteral(
        R"((?:^|[\r\n])[ \t]*(?:No line \d+ in method\b[^\r\n]*|No breakpoint number \d+\.?)[ \t]*(?=[\r\n]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression rejection(QStringLiteral(
        R"((?:^|\n)[ \t]*(?:(?:(?:error|错误)[ \t]*[:：][ \t]*)?(?:command error|login first|invalid command|unknown command|not logged in|命令错误|请先登录)(?:[ \t]*[:：,.!。！][^\r\n]*|[ \t]+[^\r\n]*|[ \t]*)|(?:error|错误)[ \t]*[:：][^\r\n]*|(?:KILL|QUIT)[ \t]+failed\b[^\r\n]*)\r?(?=\n|$))"),
        QRegularExpression::CaseInsensitiveOption);
    const QString response = reid::data::decodeDatabaseText(output);
    return rejection.match(response).hasMatch()
        || (breakpointCommand && noBreakpoint.match(response).hasMatch());
}

bool DmdbgProtocol::hasExecutionRejection(const QByteArray& output) {
    const auto tail = replyTail(reid::data::decodeDatabaseText(output));
    return isExecutionStateRejection(tail) || isRejectedResponse(tail.toUtf8());
}

DmdbgFrameInfo DmdbgProtocol::parsePausedLocation(const QString& response) {
    return parsePauseLine(replyTail(response));
}

DmdbgRuntimeState DmdbgProtocol::executionState(const QByteArray& output) {
    // DM8 follows ordinary program output with its pause or completion line.
    return executionTailState(replyTail(reid::data::decodeDatabaseText(output)));
}

DebuggerCapabilities DmdbgProtocol::capabilities(const QByteArray& help) {
    const QString text = reid::data::decodeDatabaseText(help);
    DebuggerCapabilities result;
    result.start = declaresCommand(text, QStringLiteral("RUN"))
        || declaresCommand(text, QStringLiteral("R"));
    result.stop = declaresCommand(text, QStringLiteral("KILL"));
    result.continueExecution = declaresCommand(text, QStringLiteral("CONTINUE"))
        || declaresCommand(text, QStringLiteral("C"));
    result.stepInto = declaresCommand(text, QStringLiteral("S"));
    result.stepOver = declaresCommand(text, QStringLiteral("NEXT"))
        || declaresCommand(text, QStringLiteral("N"));
    result.stepOut = declaresCommand(text, QStringLiteral("FINISH"))
        || declaresCommand(text, QStringLiteral("F"));
    result.breakpoints = declaresCommand(text, QStringLiteral("B"));
    result.stack = declaresCommand(text, QStringLiteral("BT"))
        || declaresCommand(text, QStringLiteral("BTREE"));
    result.frameNavigation = declaresCommand(text, QStringLiteral("UP"))
        && declaresCommand(text, QStringLiteral("DOWN"));
    result.variables = declaresCommand(text, QStringLiteral("P"));
    result.watch = false;
    if (!result.start || !result.stop || !result.continueExecution
            || !result.stepOver || !result.breakpoints || !result.stack
            || !result.variables) {
        result.limitation = QStringLiteral("本机 dmdbg HELP 未声明完整调试能力。");
    }
    return result;
}

QVector<DmdbgBreakpointInfo> DmdbgProtocol::parseBreakpoints(
    const QString& response) {
    QVector<DmdbgBreakpointInfo> result;
    const QStringList lines = response.split(QLatin1Char('\n'));
    static const QRegularExpression location(
        QStringLiteral(R"(\bline\s*:?\s*(\d+))"),
        QRegularExpression::CaseInsensitiveOption);
    for (const QString& raw : lines) {
        const QString line = raw.trimmed();
        const int locationOffset = line.indexOf(
            QRegularExpression(QStringLiteral(R"(\bline\s*:?\s*\d)") ,
                QRegularExpression::CaseInsensitiveOption));
        if (locationOffset < 0) continue;
        const QStringList columns = line.left(locationOffset)
            .split(QRegularExpression(QStringLiteral(R"(\s+)")), Qt::SkipEmptyParts);
        bool validNumber = false;
        const int number = columns.value(0).toInt(&validNumber);
        const QRegularExpressionMatch match = location.match(line, locationOffset);
        if (!validNumber || !match.hasMatch()) continue;
        auto clean = [](const QString& value) {
            return value.compare(QStringLiteral("NULL"), Qt::CaseInsensitive) == 0
                ? QString() : value;
        };
        DmdbgBreakpointInfo value;
        value.number = number;
        value.schema = clean(columns.value(1));
        value.packageName = clean(columns.value(2));
        value.method = clean(columns.value(3));
        value.line = match.captured(1).toInt();
        result.append(std::move(value));
    }
    return result;
}

int DmdbgProtocol::anonymousEntryBreakpoint(const QString& response, int* actualLine) {
    static const QRegularExpression ack(QStringLiteral(
        R"((?:^|[\r\n])[ \t]*(?:DBG>[ \t]*)?Breakpoint[ \t]+([1-9]\d*)[ \t]+at[ \t]+@dbg_main,[ \t]+line[ \t]*:?[ \t]*([1-9]\d*)(?=@\{|[ \t\r\n]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = ack.match(response);
    if (actualLine) *actualLine = match.captured(2).toInt();
    return match.captured(1).toInt();
}

bool DmdbgProtocol::isDeferredBreakpoint(const QString& response) {
    // DM8 PLN_INDEPENDENT=1 accepts the breakpoint before loading the method.
    return response.contains(QStringLiteral("Breakpoint make on future load method."),
        Qt::CaseInsensitive);
}

QVector<DmdbgFrameInfo> DmdbgProtocol::parseStack(const QString& response) {
    QVector<DmdbgFrameInfo> result;
    const QStringList lines = withoutReplyPrompt(response).split(QLatin1Char('\n'));
    for (const QString& raw : lines) {
        const QRegularExpressionMatch match = stackFramePattern().match(raw.trimmed());
        if (!match.hasMatch()) continue;
        const QString qualified = match.captured(2);
        const int dot = qualified.indexOf(QLatin1Char('.'));
        DmdbgFrameInfo value;
        value.index = match.captured(1).toInt();
        value.schema = dot > 0 ? qualified.left(dot) : QString();
        value.method = dot > 0 ? qualified.mid(dot + 1) : qualified;
        value.arguments = match.captured(3);
        value.line = match.captured(4).toInt();
        value.sourceText = match.captured(5).trimmed();
        result.append(std::move(value));
    }
    return result;
}

QString DmdbgProtocol::parseVariableValue(const QString& response, QString* error) {
    const QStringList lines = response.split(QLatin1Char('\n'));
    for (auto iterator = lines.crbegin(); iterator != lines.crend(); ++iterator) {
        const QString line = iterator->trimmed();
        if (!line.startsWith(QLatin1Char('$'))) continue;
        const int equals = line.indexOf(QLatin1Char('='));
        if (equals >= 0) return line.mid(equals + 1).trimmed();
    }
    if (error != nullptr) {
        for (const QString& raw : lines) {
            const QString line = raw.trimmed();
            if (line.isEmpty() || line == QStringLiteral("DBG>")) continue;
            if (line.contains(QStringLiteral("error"), Qt::CaseInsensitive)
                    || line.contains(QStringLiteral("invalid"), Qt::CaseInsensitive)
                    || line.contains(QStringLiteral("错误"))) {
                *error = line;
                break;
            }
        }
        if (error->isEmpty()) *error = QStringLiteral("无值或变量不在当前作用域");
    }
    return {};
}

QByteArray DmdbgProtocol::loginCommand() { return QByteArrayLiteral("LOGIN"); }

QByteArray DmdbgProtocol::helpCommand() { return QByteArrayLiteral("HELP"); }

QByteArray DmdbgProtocol::sqlCommand(const QString& sql) {
    QString trimmed = sql;
    trimmed.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    trimmed.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    trimmed.remove(QRegularExpression(QStringLiteral(R"(\n\s*/\s*$)")));
    // Keep leading blank lines: anonymous-block breakpoints use editor line numbers.
    while (!trimmed.isEmpty() && trimmed.back().isSpace()) trimmed.chop(1);
    static const QRegularExpression blockStart(
        QStringLiteral(R"(^\s*(?:(?:--[^\n]*\n|/\*[\s\S]*?\*/)\s*)*(BEGIN|DECLARE)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    const bool block = blockStart.match(trimmed).hasMatch();
    if (trimmed.isEmpty() || trimmed.contains(QChar::Null)
            || trimmed.contains(QRegularExpression(QStringLiteral(R"((?m)^\s*/\s*$)")))
            || SqlStatementParser::allStatements(trimmed).size() != 1
            || (block && !trimmed.endsWith(QLatin1Char(';')))
            || (!block && (trimmed.contains(QLatin1Char('\n'))
                || !trimmed.endsWith(QLatin1Char(';'))))) {
        throw std::invalid_argument(
            "dmdbg requires one SQL statement or one complete BEGIN/DECLARE block.");
    }
    return QByteArrayLiteral("SQL ") + trimmed.toUtf8()
        + (block ? QByteArrayLiteral("\n/") : QByteArray());
}

QByteArray DmdbgProtocol::breakpointCommand(const QString& method, int line) {
    if (line < 0 || (line == 0 && method.trimmed().isEmpty())) {
        throw std::invalid_argument("dmdbg breakpoint line must be positive.");
    }
    const QString name = method.trimmed().isEmpty()
        ? QString() : validatedName(method, "Invalid dmdbg breakpoint method.");
    if (line == 0) return QByteArrayLiteral("B ") + name.toUtf8();
    return QByteArrayLiteral("B ")
        + (name.isEmpty() ? QByteArray() : name.toUtf8() + ':')
        + QByteArray::number(line);
}

QByteArray DmdbgProtocol::runCommand() { return QByteArrayLiteral("RUN"); }

QByteArray DmdbgProtocol::continueCommand() { return QByteArrayLiteral("CONTINUE"); }

QByteArray DmdbgProtocol::stepOverCommand() { return QByteArrayLiteral("NEXT"); }

QByteArray DmdbgProtocol::stepIntoCommand() { return QByteArrayLiteral("S"); }

QByteArray DmdbgProtocol::stepOutCommand() { return QByteArrayLiteral("FINISH"); }

QByteArray DmdbgProtocol::stackCommand() { return QByteArrayLiteral("BT"); }

QByteArray DmdbgProtocol::breakpointsCommand() { return QByteArrayLiteral("INFO B"); }

QByteArray DmdbgProtocol::deleteBreakpointCommand(int number) {
    if (number <= 0) {
        throw std::invalid_argument("dmdbg breakpoint number must be positive.");
    }
    return QByteArrayLiteral("D ") + QByteArray::number(number);
}

QByteArray DmdbgProtocol::frameUpCommand() { return QByteArrayLiteral("UP"); }

QByteArray DmdbgProtocol::frameDownCommand() { return QByteArrayLiteral("DOWN"); }

QByteArray DmdbgProtocol::variableCommand(const QString& name) {
    return QByteArrayLiteral("P ")
        + validatedName(name, "Invalid dmdbg variable name.").toUtf8();
}

QByteArray DmdbgProtocol::killCommand() { return QByteArrayLiteral("KILL"); }

QByteArray DmdbgProtocol::quitCommand() { return QByteArrayLiteral("QUIT"); }
