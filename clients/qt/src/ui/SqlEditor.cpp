#include "SqlEditor.h"
#include "ScintillaEditorHost.h"
#include <Scintilla.h>
#include <functional>
#include <cstring>
#include <tuple>

#include <QTextDocumentFragment>
#include "Theme.h"
#include "TextTransformMenu.h"

#include "../codeintel/LanguageServerClient.h"
#include "../core/BuiltInSnippets.h"

#include <QEvent>
#include <QElapsedTimer>
#include <QFocusEvent>
#include <QGuiApplication>
#include <QAbstractItemView>
#include <QtMath>
#include <algorithm>
#include <array>
#include <QAction>
#include <QCompleter>
#include <QContextMenuEvent>
#include <QInputDialog>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPair>
#include <QResizeEvent>
#include <QSettings>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextLayout>
#include <QTextEdit>
#include <QStandardItemModel>
#include <QTreeView>
#include <QHeaderView>
#include <QHelpEvent>
#include <QToolTip>
#include <QScreen>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>
#include <QTimer>
#include <QRegularExpression>
#include <QVector>

namespace {

enum class CompletionContext {
    General,
    QualifiedName,
    Field,
};

CompletionContext completionContext(const QString& text, int position) {
    int index = qBound(0, position, text.size());
    while (index > 0 && text.at(index - 1).isSpace()) --index;
    while (index > 0 && (text.at(index - 1).isLetterOrNumber()
            || text.at(index - 1) == QLatin1Char('_')
            || text.at(index - 1) == QLatin1Char('$')
            || text.at(index - 1) == QLatin1Char('#')
            || text.at(index - 1) == QLatin1Char('"'))) {
        --index;
    }
    if (index == 0 || text.at(index - 1) != QLatin1Char('.')) {
        return CompletionContext::General;
    }
    const int qualifierEnd = index - 1;
    int qualifierStart = qualifierEnd;
    while (qualifierStart > 0 && (text.at(qualifierStart - 1).isLetterOrNumber()
            || text.at(qualifierStart - 1) == QLatin1Char('_')
            || text.at(qualifierStart - 1) == QLatin1Char('$')
            || text.at(qualifierStart - 1) == QLatin1Char('#')
            || text.at(qualifierStart - 1) == QLatin1Char('"')
            || text.at(qualifierStart - 1) == QLatin1Char('.'))) {
        --qualifierStart;
    }
    return text.mid(qualifierStart, qualifierEnd - qualifierStart).contains(QLatin1Char('.'))
        ? CompletionContext::Field : CompletionContext::QualifiedName;
}

QString completionContextName(CompletionContext context) {
    switch (context) {
    case CompletionContext::QualifiedName:
        return QStringLiteral("对象或字段");
    case CompletionContext::Field:
        return QStringLiteral("字段");
    case CompletionContext::General:
        return QStringLiteral("关键字、Schema 或对象");
    }
    return {};
}

QString objectNavigationModifierName() {
#ifdef Q_OS_MACOS
    return QStringLiteral("Command");
#else
    return QStringLiteral("Ctrl");
#endif
}

// Also accept a double-click selection that leaves both quotes outside the selection.
QString keywordReplacement(const SqlEditor& editor, int& start, int& end) {
    if (start >= end || editor.lineColumnAt(start).first != editor.lineColumnAt(end).first)
        return {};
    const auto characterAt = [&](int offset) {
        const QString value = editor.textRange(offset, offset + 1);
        return value.isEmpty() ? QChar{} : value.at(0);
    };
    const QChar quote = QLatin1Char('"');
    QString name = editor.textRange(start, end);
    const bool includesQuotes = name.size() >= 2 && name.front() == quote && name.back() == quote;
    const QChar before = start > 0 ? characterAt(start - 1) : QChar();
    const QChar after = characterAt(end);
    const bool insideQuotes = before == quote && after == quote;
    if (includesQuotes) name = name.mid(1, name.size() - 2);
    static const QRegularExpression identifier(QStringLiteral(R"(\A[\p{L}_][\p{L}\p{M}\p{N}_$#]*\z)"));
    if (!identifier.match(name).hasMatch()) return {};
    if (insideQuotes && !includesQuotes) {
        --start;
        ++end;
    }
    const auto touchesName = [quote](QChar c) {
        return c.isLetterOrNumber() || c.isMark() || c == quote || c == u'_' || c == u'$' || c == u'#';
    };
    if ((start > 0 && touchesName(characterAt(start - 1)))
            || touchesName(characterAt(end))) return {};
    return includesQuotes || insideQuotes ? name : quote + name.toUpper() + quote;
}

}  // namespace

class SqlSyntaxHighlighter final : public QSyntaxHighlighter {
public:
    explicit SqlSyntaxHighlighter(QTextDocument* document, const QPalette& palette,
            const SqlSyntaxHighlightingSettings& settings)
        : QSyntaxHighlighter(document) {
        palette_ = palette;
        updateSettings(settings);
    }

    void updatePalette(const QPalette& palette) {
        palette_ = palette;
        applyStyle(keyword_, settings_.keywords);
        applyStyle(comment_, settings_.comments);
        applyStyle(string_, settings_.strings);
        applyStyle(number_, settings_.numbers);
        applyStyle(symbol_, settings_.symbols);
        applyStyle(custom_, settings_.custom);
        rehighlight();
    }

    bool enabled() const { return settings_.enabled; }

    int nativeStyle(const QTextCharFormat& format) const {
        if (&format == &keyword_) return 1;
        if (&format == &comment_) return 2;
        if (&format == &string_) return 3;
        if (&format == &number_) return 4;
        if (&format == &symbol_) return 5;
        if (&format == &custom_) return 6;
        return 0;
    }

    std::array<QTextCharFormat, 6> formats() const {
        return {keyword_, comment_, string_, number_, symbol_, custom_};
    }

    void updateSettings(const SqlSyntaxHighlightingSettings& settings) {
        settings_ = settings;
        QStringList escaped;
        for (const QString& keyword : settings_.customKeywords) {
            const QString normalized = keyword.trimmed();
            if (!normalized.isEmpty()) {
                escaped.append(QRegularExpression::escape(normalized));
            }
        }
        customKeywords_ = escaped.isEmpty()
            ? QRegularExpression(QStringLiteral("(?!)"))
            : QRegularExpression(QStringLiteral(
                "(?<![A-Za-z0-9_$#])(?:%1)(?![A-Za-z0-9_$#])")
                .arg(escaped.join(QLatin1Char('|'))),
                QRegularExpression::CaseInsensitiveOption);
        updatePalette(palette_);
    }

protected:
    void highlightBlock(const QString& text) override {
        const int state = styleLine(text, previousBlockState(),
            [this](int start, int length, const QTextCharFormat& format) {
                setFormat(start, length, format);
            });
        setCurrentBlockState(state);
    }

public:
    int styleLine(const QString& text, int previousState,
        const std::function<void(int, int, const QTextCharFormat&)>& setFormat) const {
        int state = 0;
        const auto setCurrentBlockState = [&](int value) { state = value; };
        if (!settings_.enabled) return state;
        // Sorted ASCII keyword table enables zero-allocation binary lookup per token.
        static const auto sortedKeywords = []() {
            auto keywords = std::array{
                QLatin1StringView("SELECT"), QLatin1StringView("FROM"), QLatin1StringView("WHERE"),
                QLatin1StringView("JOIN"), QLatin1StringView("LEFT"), QLatin1StringView("RIGHT"),
                QLatin1StringView("FULL"), QLatin1StringView("INNER"), QLatin1StringView("OUTER"),
                QLatin1StringView("CROSS"), QLatin1StringView("NATURAL"), QLatin1StringView("ON"),
                QLatin1StringView("USING"), QLatin1StringView("INSERT"), QLatin1StringView("INTO"),
                QLatin1StringView("VALUES"), QLatin1StringView("UPDATE"), QLatin1StringView("SET"),
                QLatin1StringView("DELETE"), QLatin1StringView("MERGE"), QLatin1StringView("MATCHED"),
                QLatin1StringView("RETURNING"), QLatin1StringView("CREATE"), QLatin1StringView("ALTER"),
                QLatin1StringView("DROP"), QLatin1StringView("OR"), QLatin1StringView("REPLACE"),
                QLatin1StringView("PROCEDURE"), QLatin1StringView("FUNCTION"), QLatin1StringView("PACKAGE"),
                QLatin1StringView("BODY"), QLatin1StringView("TRIGGER"), QLatin1StringView("INDEX"),
                QLatin1StringView("TABLE"), QLatin1StringView("VIEW"), QLatin1StringView("SEQUENCE"),
                QLatin1StringView("SYNONYM"), QLatin1StringView("BEGIN"), QLatin1StringView("END"),
                QLatin1StringView("DECLARE"), QLatin1StringView("EXCEPTION"), QLatin1StringView("RETURN"),
                QLatin1StringView("AS"), QLatin1StringView("IS"), QLatin1StringView("AND"),
                QLatin1StringView("NOT"), QLatin1StringView("NULL"), QLatin1StringView("ORDER"),
                QLatin1StringView("GROUP"), QLatin1StringView("BY"), QLatin1StringView("HAVING"),
                QLatin1StringView("UNION"), QLatin1StringView("INTERSECT"), QLatin1StringView("MINUS"),
                QLatin1StringView("EXCEPT"), QLatin1StringView("CORRESPONDING"), QLatin1StringView("ALL"),
                QLatin1StringView("DISTINCT"), QLatin1StringView("CASE"), QLatin1StringView("WHEN"),
                QLatin1StringView("THEN"), QLatin1StringView("ELSE"), QLatin1StringView("LOOP"),
                QLatin1StringView("WHILE"), QLatin1StringView("FOR"), QLatin1StringView("EXIT"),
                QLatin1StringView("CONTINUE"), QLatin1StringView("IF"), QLatin1StringView("ELSIF"),
                QLatin1StringView("TYPE"), QLatin1StringView("RECORD"), QLatin1StringView("CONSTANT"),
                QLatin1StringView("CURSOR"), QLatin1StringView("OF"), QLatin1StringView("IN"),
                QLatin1StringView("OUT"), QLatin1StringView("INOUT"), QLatin1StringView("DEFAULT"),
                QLatin1StringView("BOOLEAN"), QLatin1StringView("NUMBER"), QLatin1StringView("INTEGER"),
                QLatin1StringView("INT"), QLatin1StringView("DECIMAL"), QLatin1StringView("NUMERIC"),
                QLatin1StringView("CHAR"), QLatin1StringView("VARCHAR"), QLatin1StringView("VARCHAR2"),
                QLatin1StringView("TEXT"), QLatin1StringView("DATE"), QLatin1StringView("TIME"),
                QLatin1StringView("TIMESTAMP"), QLatin1StringView("INTERVAL"), QLatin1StringView("CLOB"),
                QLatin1StringView("BLOB"), QLatin1StringView("COMMIT"), QLatin1StringView("ROLLBACK"),
                QLatin1StringView("SAVEPOINT"), QLatin1StringView("RAISE"), QLatin1StringView("PRAGMA"),
                QLatin1StringView("BULK"), QLatin1StringView("COLLECT"), QLatin1StringView("LIMIT"),
                QLatin1StringView("OFFSET"), QLatin1StringView("FETCH"), QLatin1StringView("ROW"),
                QLatin1StringView("ROWS"), QLatin1StringView("ONLY"), QLatin1StringView("FIRST"),
                QLatin1StringView("NEXT"), QLatin1StringView("LAST"), QLatin1StringView("ASC"),
                QLatin1StringView("DESC"), QLatin1StringView("NULLS"), QLatin1StringView("CONNECT"),
                QLatin1StringView("START"), QLatin1StringView("PRIOR"), QLatin1StringView("NOCYCLE"),
                QLatin1StringView("PIVOT"), QLatin1StringView("UNPIVOT"), QLatin1StringView("INCLUDE"),
                QLatin1StringView("TOP"), QLatin1StringView("PERCENT"), QLatin1StringView("TIES"),
                QLatin1StringView("WITH"), QLatin1StringView("RECURSIVE"), QLatin1StringView("BETWEEN"),
                QLatin1StringView("LIKE"), QLatin1StringView("EXISTS"), QLatin1StringView("TRUE"),
                QLatin1StringView("FALSE"), QLatin1StringView("OPEN"), QLatin1StringView("CLOSE"),
                QLatin1StringView("EXECUTE"), QLatin1StringView("IMMEDIATE"), QLatin1StringView("CURRENT"),
                QLatin1StringView("OVER"), QLatin1StringView("PARTITION"), QLatin1StringView("SUBPARTITION"),
                QLatin1StringView("RANGE"), QLatin1StringView("PRECEDING"), QLatin1StringView("FOLLOWING"),
                QLatin1StringView("UNBOUNDED"), QLatin1StringView("XML"), QLatin1StringView("AUTHID"),
                QLatin1StringView("CURRENT_USER"), QLatin1StringView("DEFINER"), QLatin1StringView("SUBTYPE"),
                QLatin1StringView("RESULT_CACHE"), QLatin1StringView("DETERMINISTIC"),
                QLatin1StringView("PIPELINED"), QLatin1StringView("NOCOPY"),
            };
            std::sort(keywords.begin(), keywords.end());
            return keywords;
        }();
        const auto isIdentChar = [](QChar ch) {
            const ushort u = ch.unicode();
            return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z')
                || (u >= '0' && u <= '9') || u == '_' || u == '$' || u == '#';
        };
        const auto isSymbolChar = [](QChar ch) {
            switch (ch.unicode()) {
            case '+': case '-': case '*': case '/': case '%': case '=':
            case '<': case '>': case '!': case '|': case '&': case '^':
            case '~': case ':': case ';': case ',': case '.': case '(':
            case ')': case '[': case ']': case '{': case '}':
                return true;
            default:
                return false;
            }
        };
        const auto highlightCode = [&](int start, int end) {
            if (start >= end) return;
            // Single-pass lexical scan replaces per-line regex passes on large packages.
            int pos = start;
            while (pos < end) {
                const QChar ch = text.at(pos);
                const ushort u = ch.unicode();
                if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_' || u == '$' || u == '#') {
                    const int wordStart = pos++;
                    while (pos < end && isIdentChar(text.at(pos))) ++pos;
                    if (settings_.keywords.enabled) {
                        const int len = pos - wordStart;
                        if (len >= 2 && len <= 16) {
                            char upper[16];
                            bool ascii = true;
                            for (int i = 0; i < len; ++i) {
                                const ushort c = text.at(wordStart + i).unicode();
                                if (c > 0x7F) { ascii = false; break; }
                                upper[i] = static_cast<char>((c >= 'a' && c <= 'z') ? (c - 32) : c);
                            }
                            if (ascii && std::binary_search(sortedKeywords.begin(), sortedKeywords.end(),
                                    QLatin1StringView(upper, len))) {
                                setFormat(wordStart, len, keyword_);
                            }
                        }
                    }
                    continue;
                }
                if ((u >= '0' && u <= '9')
                        || (u == '.' && pos + 1 < end && text.at(pos + 1).isDigit()
                            && (pos == start || !isIdentChar(text.at(pos - 1))))) {
                    const int numStart = pos;
                    if (u == '0' && pos + 2 < end
                            && (text.at(pos + 1) == QLatin1Char('x') || text.at(pos + 1) == QLatin1Char('X'))) {
                        pos += 2;
                        while (pos < end) {
                            const ushort h = text.at(pos).unicode();
                            if ((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') || (h >= 'A' && h <= 'F')) ++pos;
                            else break;
                        }
                    } else {
                        while (pos < end && text.at(pos).isDigit()) ++pos;
                        if (pos < end && text.at(pos) == QLatin1Char('.')) {
                            ++pos;
                            while (pos < end && text.at(pos).isDigit()) ++pos;
                        }
                        if (pos < end && (text.at(pos) == QLatin1Char('e') || text.at(pos) == QLatin1Char('E'))) {
                            int expPos = pos + 1;
                            if (expPos < end && (text.at(expPos) == QLatin1Char('+') || text.at(expPos) == QLatin1Char('-'))) {
                                ++expPos;
                            }
                            if (expPos < end && text.at(expPos).isDigit()) {
                                pos = expPos;
                                while (pos < end && text.at(pos).isDigit()) ++pos;
                            }
                        }
                    }
                    if (pos < end && isIdentChar(text.at(pos))) {
                        while (pos < end && isIdentChar(text.at(pos))) ++pos;
                    } else if (settings_.numbers.enabled) {
                        setFormat(numStart, pos - numStart, number_);
                    }
                    continue;
                }
                if (isSymbolChar(ch)) {
                    const int symStart = pos++;
                    while (pos < end && isSymbolChar(text.at(pos))) {
                        if (text.at(pos) == QLatin1Char('.') && pos + 1 < end && text.at(pos + 1).isDigit()) break;
                        ++pos;
                    }
                    if (settings_.symbols.enabled) setFormat(symStart, pos - symStart, symbol_);
                    continue;
                }
                ++pos;
            }
            if (settings_.custom.enabled && !settings_.customKeywords.isEmpty()) {
                const auto code = QStringView(text).sliced(start, end - start);
                auto iterator = customKeywords_.globalMatchView(code);
                while (iterator.hasNext()) {
                    const auto match = iterator.next();
                    setFormat(start + match.capturedStart(), match.capturedLength(), custom_);
                }
            }
        };

        const QTextCharFormat plain;
        int index = 0;
        bool inString = previousState == 2;
        bool inIdentifier = previousState == 3;
        if (inString && text.isEmpty()) setCurrentBlockState(2);
        if (inIdentifier && text.isEmpty()) setCurrentBlockState(3);
        if (previousState == 1) {
            const int end = text.indexOf(QStringLiteral("*/"));
            if (end < 0) {
                setFormat(0, text.size(), settings_.comments.enabled ? comment_ : plain);
                setCurrentBlockState(1);
                return state;
            }
            setFormat(0, end + 2, settings_.comments.enabled ? comment_ : plain);
            index = end + 2;
        }
        int codeStart = index;
        while (index < text.size()) {
            if (!inString && (inIdentifier || text.at(index) == QLatin1Char('"'))) {
                highlightCode(codeStart, index);
                const int start = index;
                if (!inIdentifier) ++index;
                inIdentifier = true;
                while (index < text.size()) {
                    if (text.at(index) != QLatin1Char('"')) { ++index; continue; }
                    if (index + 1 < text.size() && text.at(index + 1) == QLatin1Char('"')) {
                        index += 2;
                        continue;
                    }
                    ++index;
                    inIdentifier = false;
                    break;
                }
                setFormat(start, index - start, plain);
                if (inIdentifier) setCurrentBlockState(3);
                codeStart = index;
                continue;
            }
            if (inString || text.at(index) == QLatin1Char('\'')) {
                highlightCode(codeStart, index);
                const int start = index;
                if (!inString) ++index;
                inString = true;
                while (index < text.size()) {
                    if (text.at(index) != QLatin1Char('\'')) {
                        ++index;
                        continue;
                    }
                    if (index + 1 < text.size() && text.at(index + 1) == QLatin1Char('\'')) {
                        index += 2;
                        continue;
                    }
                    ++index;
                    inString = false;
                    break;
                }
                setFormat(start, index - start, settings_.strings.enabled ? string_ : plain);
                if (inString) setCurrentBlockState(2);
                codeStart = index;
                continue;
            }
            if (text[index] == QLatin1Char('-') && index + 1 < text.size() && text[index + 1] == QLatin1Char('-')) {
                highlightCode(codeStart, index);
                setFormat(index, text.size() - index,
                    settings_.comments.enabled ? comment_ : plain);
                return state;
            }
            if (text[index] == QLatin1Char('/') && index + 1 < text.size() && text[index + 1] == QLatin1Char('*')) {
                highlightCode(codeStart, index);
                const int end = text.indexOf(QStringLiteral("*/"), index + 2);
                if (end < 0) {
                    setFormat(index, text.size() - index,
                        settings_.comments.enabled ? comment_ : plain);
                    setCurrentBlockState(1);
                    return state;
                }
                setFormat(index, end + 2 - index,
                    settings_.comments.enabled ? comment_ : plain);
                index = end + 2;
                codeStart = index;
                continue;
            }
            ++index;
        }
        highlightCode(codeStart, index);
        return state;
    }

private:
    void applyStyle(QTextCharFormat& format, const SqlSyntaxStyle& style) {
        const bool dark = palette_.color(QPalette::Base).lightness() < 128;
        if (Theme::HighContrast::active()) format.setForeground(palette_.color(QPalette::Text));
        else format.setForeground(dark ? style.darkColor : style.lightColor);
        format.setFontWeight(style.bold ? QFont::Bold : QFont::Normal);
        format.setFontItalic(style.italic);
    }

    SqlSyntaxHighlightingSettings settings_;
    QPalette palette_;
    QRegularExpression customKeywords_;
    QTextCharFormat keyword_;
    QTextCharFormat string_;
    QTextCharFormat comment_;
    QTextCharFormat number_;
    QTextCharFormat symbol_;
    QTextCharFormat custom_;
};

SqlSyntaxHighlightingSettings SqlEditor::defaultSyntaxHighlightingSettings() {
    SqlSyntaxHighlightingSettings settings;
    settings.keywords = {true, true, false,
        Theme::semanticColor(Theme::SemanticColor::SyntaxKeyword, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxKeyword, true)};
    settings.comments = {true, false, true,
        Theme::semanticColor(Theme::SemanticColor::SyntaxComment, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxComment, true)};
    settings.strings = {true, false, false,
        Theme::semanticColor(Theme::SemanticColor::SyntaxString, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxString, true)};
    settings.numbers = {true, false, false,
        Theme::semanticColor(Theme::SemanticColor::SyntaxNumber, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxNumber, true)};
    settings.symbols = {true, false, false,
        Theme::semanticColor(Theme::SemanticColor::SyntaxSymbol, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxSymbol, true)};
    settings.custom = {true, false, false,
        Theme::semanticColor(Theme::SemanticColor::SyntaxCustom, false),
        Theme::semanticColor(Theme::SemanticColor::SyntaxCustom, true)};
    return settings;
}

SqlSyntaxHighlightingSettings SqlEditor::syntaxHighlightingSettings() {
    QSettings stored;
    SqlSyntaxHighlightingSettings result = defaultSyntaxHighlightingSettings();
    result.enabled = stored.value(
        QStringLiteral("settings/syntaxHighlighting/enabled"), result.enabled).toBool();
    const auto loadStyle = [&stored](const QString& id, SqlSyntaxStyle* style) {
        const SqlSyntaxStyle defaults = *style;
        const QString prefix = QStringLiteral("settings/syntaxHighlighting/") + id + QLatin1Char('/');
        style->enabled = stored.value(prefix + QStringLiteral("enabled"), style->enabled).toBool();
        style->bold = stored.value(prefix + QStringLiteral("bold"), style->bold).toBool();
        style->italic = stored.value(prefix + QStringLiteral("italic"), style->italic).toBool();
        const QColor light(stored.value(
            prefix + QStringLiteral("lightColor"), style->lightColor.name()).toString());
        const QColor dark(stored.value(
            prefix + QStringLiteral("darkColor"), style->darkColor.name()).toString());
        if (light.isValid()) style->lightColor = light;
        if (dark.isValid()) style->darkColor = dark;
        // Upgrade the complete old preset; keep custom colors or font choices.
        const bool oldComment = id == QStringLiteral("comments")
            && light == QColor(QStringLiteral("#5F6E82")) && dark == QColor(QStringLiteral("#AEAEB2"));
        const bool oldString = id == QStringLiteral("strings")
            && light == QColor(QStringLiteral("#9B5938")) && dark == QColor(QStringLiteral("#FF9F0A"));
        if ((oldComment || oldString) && style->enabled && !style->bold && !style->italic)
            *style = defaults;
    };
    loadStyle(QStringLiteral("keywords"), &result.keywords);
    loadStyle(QStringLiteral("comments"), &result.comments);
    loadStyle(QStringLiteral("strings"), &result.strings);
    loadStyle(QStringLiteral("numbers"), &result.numbers);
    loadStyle(QStringLiteral("symbols"), &result.symbols);
    loadStyle(QStringLiteral("custom"), &result.custom);
    result.customKeywords = stored.value(
        QStringLiteral("settings/syntaxHighlighting/customKeywords")).toStringList();
    result.customKeywords.removeDuplicates();
    return result;
}

void SqlEditor::saveSyntaxHighlightingSettings(
        const SqlSyntaxHighlightingSettings& settings) {
    QSettings stored;
    stored.setValue(QStringLiteral("settings/syntaxHighlighting/enabled"), settings.enabled);
    const auto saveStyle = [&stored](const QString& id, const SqlSyntaxStyle& style) {
        const QString prefix = QStringLiteral("settings/syntaxHighlighting/") + id + QLatin1Char('/');
        stored.setValue(prefix + QStringLiteral("enabled"), style.enabled);
        stored.setValue(prefix + QStringLiteral("bold"), style.bold);
        stored.setValue(prefix + QStringLiteral("italic"), style.italic);
        stored.setValue(prefix + QStringLiteral("lightColor"), style.lightColor.name());
        stored.setValue(prefix + QStringLiteral("darkColor"), style.darkColor.name());
    };
    saveStyle(QStringLiteral("keywords"), settings.keywords);
    saveStyle(QStringLiteral("comments"), settings.comments);
    saveStyle(QStringLiteral("strings"), settings.strings);
    saveStyle(QStringLiteral("numbers"), settings.numbers);
    saveStyle(QStringLiteral("symbols"), settings.symbols);
    saveStyle(QStringLiteral("custom"), settings.custom);
    stored.setValue(QStringLiteral("settings/syntaxHighlighting/customKeywords"),
        settings.customKeywords);
    stored.sync();
}

class LineNumberArea final : public QWidget {
public:
    explicit LineNumberArea(SqlEditor* editor)
        : QWidget(editor), editor_(editor) {
        setAccessibleName(QStringLiteral("SQL 行号"));
    }

    QSize sizeHint() const override {
        return {editor_->lineNumberAreaWidth(), 0};
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        editor_->paintLineNumberArea(event);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton
                && editor_->property("doubleClickBreakpointGutter").toBool()) {
            event->accept();
            return;
        }
        if (event->button() == Qt::LeftButton || event->button() == Qt::RightButton) {
            const QPoint global = event->globalPosition().toPoint();
            editor_->handleLineNumberClick(qRound(event->position().y()),
                event->button() == Qt::RightButton ? &global : nullptr);
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton
                && editor_->property("doubleClickBreakpointGutter").toBool()) {
            editor_->handleLineNumberClick(qRound(event->position().y()));
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

private:
    SqlEditor* editor_;
};

SqlEditor::SqlEditor(QWidget* parent, bool nativeProgramEditor)
    : QPlainTextEdit(parent), lineNumberArea_(new LineNumberArea(this)), completer_(new QCompleter(this)) {
    if (nativeProgramEditor) {
        auto host = std::make_unique<ScintillaEditorHost>(*this);
        if (host->isValid()) {
            native_ = std::move(host);
            lineNumberArea_->hide();
            setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        } else if (QGuiApplication::platformName() == QStringLiteral("windows")) {
            qWarning("Scintilla could not create the program editor window");
        }
    }
    setFont(Theme::editorFont());
    completionWords_ = {
        QStringLiteral("SELECT"), QStringLiteral("FROM"), QStringLiteral("WHERE"),
        QStringLiteral("JOIN"), QStringLiteral("LEFT JOIN"), QStringLiteral("INNER JOIN"),
        QStringLiteral("INSERT INTO"), QStringLiteral("UPDATE"), QStringLiteral("DELETE FROM"),
        QStringLiteral("CREATE OR REPLACE"), QStringLiteral("PROCEDURE"), QStringLiteral("FUNCTION"),
        QStringLiteral("PACKAGE"), QStringLiteral("TRIGGER"), QStringLiteral("BEGIN"),
        QStringLiteral("END"), QStringLiteral("DECLARE"), QStringLiteral("EXCEPTION"),
        QStringLiteral("COMMIT"), QStringLiteral("ROLLBACK"), QStringLiteral("ORDER BY"),
        QStringLiteral("GROUP BY"), QStringLiteral("HAVING"), QStringLiteral("UNION ALL")};
    completer_->setWidget(this);
    completer_->setCaseSensitivity(Qt::CaseInsensitive);
    completer_->setCompletionMode(QCompleter::PopupCompletion);
    completer_->setModelSorting(QCompleter::UnsortedModel);
    completionModel_ = new QStandardItemModel(completer_);
    completer_->setModel(completionModel_);
    auto* popup = new QTreeView();
    popup->setObjectName(QStringLiteral("sqlCompletionPopup"));
    popup->setRootIsDecorated(false);
    popup->setUniformRowHeights(true);
    popup->setSelectionBehavior(QAbstractItemView::SelectRows);
    popup->setEditTriggers(QAbstractItemView::NoEditTriggers);
    popup->setAccessibleName(QStringLiteral("SQL 字段与对象补全"));
    completer_->setPopup(popup);
    completer_->setCompletionColumn(0);
    completer_->setMaxVisibleItems(12);
    popup->installEventFilter(this);
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this]() {
        if (completionTimer_ != nullptr && completionTimer_->isActive()) completionTimer_->stop();
        if (!property("completionDismissed").toBool()) setProperty("completionDismissed", true);
        if (completer_->popup()->isVisible()) completer_->popup()->hide();
    });
    completionTimer_ = new QTimer(this);
    completionTimer_->setSingleShot(true);
    completionTimer_->setInterval(120);
    connect(completionTimer_, &QTimer::timeout, this, [this]() {
        if (hasEditorFocus()) {
            (void)LanguageServerClient::instance()->requestCompletions(this);
        }
    });
    connect(completer_, QOverload<const QModelIndex&>::of(&QCompleter::activated),
        this, [this](const QModelIndex& completion) {
            const auto [row, end] = lineColumnAt(cursorOffset());
            const QString text = lineText(row);
            const int base = offsetAtLineColumn(row, 0);
            int start = completionPrefixStart(text, end);
            int replacementEnd = end;
            if (start > 1 && text.at(start - 1) == QLatin1Char('"')
                    && text.at(start - 2) == QLatin1Char('.')) {
                --start;
                if (end < text.size() && text.at(end) == QLatin1Char('"')) ++replacementEnd;
            }
            replaceTextRange(base + start, base + replacementEnd, completionInsertionText(text, end,
                completion.siblingAtColumn(0).data(Qt::UserRole).toString()));
            completionTimer_->stop();
        });
    setCompletionWords(completionWords_);
    syntaxHighlighter_ = new SqlSyntaxHighlighter(
        native_ ? nullptr : document(), palette(), syntaxHighlightingSettings());
    if (native_) {
        syntaxHighlighter_->setParent(this);
        nativeStyleTimer_ = new QTimer(this);
        nativeStyleTimer_->setSingleShot(true);
        nativeStyleTimer_->setInterval(12);
        connect(nativeStyleTimer_, &QTimer::timeout, this, &SqlEditor::processScintillaStyling);
        nativeBraceTimer_ = new QTimer(this);
        nativeBraceTimer_->setSingleShot(true);
        nativeBraceTimer_->setInterval(90);
        connect(nativeBraceTimer_, &QTimer::timeout, this, &SqlEditor::updateScintillaBraceMatch);
        applyScintillaAppearance();
    }
    connect(this, &QPlainTextEdit::blockCountChanged, this, [this]() {
        updateLineNumberAreaWidth();
    });
    connect(this, &QPlainTextEdit::updateRequest, this, [this](const QRect& rect, int dy) {
        updateLineNumberArea(rect, dy);
    });
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this]() {
        if (native_) return;
        const int currentBlock = textCursor().blockNumber();
        if (currentBlock != lastCursorBlock_) {
            const int previousBlock = lastCursorBlock_;
            lastCursorBlock_ = currentBlock;
            updateLineNumberForBlock(previousBlock);
            updateLineNumberForBlock(currentBlock);
        }
        updateExtraSelections();
    });
    connect(document(), &QTextDocument::contentsChange, this, [this](int position, int removed, int added) {
        emit textEdited(position, removed, added, {});
    });
    connect(document(), &QTextDocument::modificationChanged, this, &SqlEditor::textModificationChanged);
    connect(document(), &QTextDocument::contentsChanged, this, [this]() {
        commentAnchor_ = -1;
        blockCommentRevision_ = -1;
        clearDiagnostic();
    });

    if (!native_) {
        updateSelectionStyle();
        updateLineNumberAreaWidth();
        highlightCurrentLine();
    }
    LanguageServerClient::instance()->registerEditor(this);
}

SqlEditor::~SqlEditor() = default;

void SqlEditor::reloadSyntaxHighlighting() {
    if (syntaxHighlighter_ != nullptr) {
        syntaxHighlighter_->updateSettings(syntaxHighlightingSettings());
        if (native_) applyScintillaAppearance();
    }
}

void SqlEditor::setCompletionWords(QStringList words) {
    if (property("sqlCompletionIsolated").toBool()) return;
    words.append(completionWords_);
    words.removeDuplicates();
    words.sort(Qt::CaseInsensitive);
    completionWords_ = std::move(words);
}

void SqlEditor::showCompletions() {
    setProperty("completionDismissed", false);
    if (LanguageServerClient::instance()->requestCompletions(this)) return;
    if (property("sqlCompletionIsolated").toBool()) {
        showCompletionStatus(QStringLiteral("补全服务尚未就绪，请稍后使用补全快捷键重试。"));
        return;
    }
    showCompletionList(completionWords_);
}

void SqlEditor::applyLanguageCompletions(
    const QStringList& labels, const QStringList& displayTexts) {
    QHash<QString, QString> insertTexts;
    const qsizetype count = qMin(labels.size(), displayTexts.size());
    for (qsizetype index = 0; index < count; ++index) {
        insertTexts.insert(displayTexts[index], labels[index]);
    }
    showCompletionList(displayTexts, insertTexts);
}

void SqlEditor::showCompletionList(
    const QStringList& words, const QHash<QString, QString>& insertTexts) {
    QList<SqlCompletionItem> items;
    for (const QString& word : words) {
        items.append({word, insertTexts.value(word, word), {}, {}});
    }
    applyCompletionItems(items);
}

int SqlEditor::completionPrefixStart(const QString& text, int position) {
    int start = qBound(0, position, text.size());
    while (start > 0) {
        const QChar c = text.at(start - 1);
        if (!c.isLetterOrNumber() && c != QLatin1Char('_')
                && c != QLatin1Char('$') && c != QLatin1Char('#')) break;
        --start;
    }
    return start;
}

QString SqlEditor::completionInsertionText(const QString& text, int position, const QString& insertion) {
    if (position < 0 || position >= text.size()) return insertion;
    static const QRegularExpression word(QStringLiteral("^[A-Za-z_][A-Za-z0-9_$#]*"));
    const QString next = word.match(text.mid(position)).captured().toUpper();
    static const QSet<QString> clauses{QStringLiteral("FROM"), QStringLiteral("WHERE"),
        QStringLiteral("JOIN"), QStringLiteral("ORDER"), QStringLiteral("GROUP"),
        QStringLiteral("HAVING"), QStringLiteral("UNION")};
    if (!next.isEmpty() && (completionPrefixStart(text, position) == position || clauses.contains(next))) {
        return insertion + QLatin1Char(' ');
    }
    return insertion;
}

void SqlEditor::showCompletionStatus(const QString& message) {
    if (!hasEditorFocus() || property("completionDismissed").toBool()) return;
    QString contextualMessage = message;
    const int position = cursorOffset();
    const QString snippet = textRange(qMax(0, position - 2048), position);
    const CompletionContext context = completionContext(snippet, snippet.size());
    if (message.contains(QStringLiteral("未找到可见字段"))
            || message.contains(QStringLiteral("未找到确定的字段"))) {
        contextualMessage = context == CompletionContext::Field
            ? QStringLiteral("当前字段语境未找到可见字段，请检查对象名、Schema 和权限。")
            : QStringLiteral("当前%1语境未找到可用补全项，请检查名称、连接和权限。")
                .arg(completionContextName(context));
    }
    QToolTip::showText(viewport()->mapToGlobal(cursorRect().bottomLeft()), contextualMessage, this);
}

void SqlEditor::applyCompletionItems(const QList<SqlCompletionItem>& items) {
    if (!hasEditorFocus() || property("completionDismissed").toBool()) return;
    completionModel_->clear();
    completionModel_->setHorizontalHeaderLabels({QStringLiteral("名称"), QStringLiteral("所属对象"), QStringLiteral("类型／说明")});
    for (const auto& item : items) {
        auto* name = new QStandardItem(item.name);
        name->setData(item.insertText, Qt::UserRole);
        name->setToolTip(item.name + QStringLiteral("\n") + item.owner + QStringLiteral("\n") + item.detail);
        completionModel_->appendRow({name, new QStandardItem(item.owner), new QStandardItem(item.detail)});
    }
    const auto [line, localPos] = lineColumnAt(cursorOffset());
    const QString lineText = this->lineText(line);
    const int prefixStart = completionPrefixStart(lineText, localPos);
    completer_->setCompletionPrefix(lineText.mid(prefixStart, localPos - prefixStart));
    if (completer_->completionCount() == 0) {
        completer_->popup()->hide();
        return;
    }
    QRect location = cursorRect();
    auto* popup = qobject_cast<QTreeView*>(completer_->popup());
    if (popup == nullptr) return;
    popup->header()->setStretchLastSection(true);
    const QFontMetrics metrics(popup->fontMetrics());
    const auto columnWidth = [&items, &metrics](int column, int minimum, int maximum) {
        int width = minimum;
        for (const SqlCompletionItem& item : items) {
            const QString& text = column == 0 ? item.name : column == 1 ? item.owner : item.detail;
            width = qMax(width, metrics.horizontalAdvance(text) + 16);
        }
        return qBound(minimum, width, maximum);
    };
    popup->setColumnWidth(0, columnWidth(0, 140, 240));
    popup->setColumnWidth(1, columnWidth(1, 96, 180));
    popup->setColumnWidth(2, columnWidth(2, 120, 280));
    QScreen* currentScreen = screen();
    const QRect available = currentScreen == nullptr ? QRect() : currentScreen->availableGeometry();
    const QPoint globalCursor = viewport()->mapToGlobal(location.bottomLeft());
    const int availableBelow = available.isValid() ? available.bottom() - globalCursor.y() - 12 : 300;
    const int availableAbove = available.isValid() ? globalCursor.y() - available.top() - 12 : 300;
    const int rowHeight = qMax(24, popup->sizeHintForRow(0));
    const int headerHeight = qMax(24, popup->header()->sizeHint().height());
    const int visibleRows = qBound(4, qMin(static_cast<int>(items.size()), qMax(4,
        qMax(availableBelow, availableAbove) - headerHeight) / rowHeight), 10);
    completer_->setMaxVisibleItems(visibleRows);
    popup->setMaximumHeight(headerHeight + rowHeight * visibleRows + 4);
    const int popupWidth = popup->columnWidth(0) + popup->columnWidth(1)
        + popup->columnWidth(2) + 4;
    location.setWidth(qMin(popupWidth,
        available.isValid() ? qMax(280, available.width() - 32) : 640));
    QToolTip::hideText();
    completer_->complete(location);
}

bool SqlEditor::canCommentSelection() const {
    if (isReadOnly()) return false;
    const int anchor = selectionAnchor();
    const int end = cursorOffset();
    if (anchor == end) return false;
    const bool forward = end > anchor;
    if (commentAnchor_ != anchor || (commentCheckedEnd_ > anchor) != forward) {
        commentAnchor_ = anchor;
        commentCheckedEnd_ = anchor;
        nearestCommentMarker_ = -1;
    }
    const bool extendsRange = forward ? end > commentCheckedEnd_ : end < commentCheckedEnd_;
    if (nearestCommentMarker_ < 0 && extendsRange) {
        // Include the character at the join so a delimiter crossing it is detected.
        const int join = forward ? qMax(anchor, commentCheckedEnd_ - 1)
                                 : qMin(anchor, commentCheckedEnd_ + 1);
        const int extensionStart = qMin(join, end);
        const QString added = textRange(extensionStart, qMax(join, end));
        const auto nearestInDirection = [&](const QString& marker) {
            return forward ? added.indexOf(marker) : added.lastIndexOf(marker);
        };
        const auto opening = nearestInDirection(QStringLiteral("/*"));
        const auto closing = nearestInDirection(QStringLiteral("*/"));
        const auto nearest = forward && opening >= 0 && closing >= 0
            ? qMin(opening, closing) : qMax(opening, closing);
        if (nearest >= 0) nearestCommentMarker_ = extensionStart + nearest;
        commentCheckedEnd_ = end;
    }
    return nearestCommentMarker_ < qMin(anchor, end)
        || nearestCommentMarker_ + 2 > qMax(anchor, end);
}

QPair<int, int> SqlEditor::selectedBlockComment() const {
    const auto [rawStart, rawEnd] = selectionRange();
    const int revision = textRevision();
    if (blockCommentRevision_ == revision
            && blockCommentStart_ == rawStart && blockCommentEnd_ == rawEnd) {
        return blockCommentResult_;
    }
    const auto cacheResult = [&](QPair<int, int> result) {
        blockCommentRevision_ = revision;
        blockCommentStart_ = rawStart;
        blockCommentEnd_ = rawEnd;
        blockCommentResult_ = result;
        return result;
    };
    int start = rawStart;
    int end = rawEnd;
    const bool selected = start != end;
    const auto spaceAt = [this](int offset) {
        const QString value = textRange(offset, offset + 1);
        return !value.isEmpty() && value.at(0).isSpace();
    };
    while (start < end && spaceAt(start)) ++start;
    while (end > start && spaceAt(end - 1)) --end;

    int line = lineColumnAt(start).first;
    if (syntaxHighlighter_->enabled()) {
        if (native_) styleScintillaThrough(native_->byteAt(start));
        const auto state = [this](int row) -> int {
            return native_ ? native_->send(SCI_GETLINESTATE, row)
                : document()->findBlockByNumber(row).userState();
        };
        while (line > 0 && state(line - 1) != 0) --line;
    } else {
        line = 0;
    }
    int opener = -1;
    QChar quote;
    for (; line < blockCount(); ++line) {
        const QString text = lineText(line);
        const int base = offsetAtLineColumn(line, 0);
        for (int i = 0; i < text.size(); ++i) {
            const int position = base + i;
            if (position > start && opener < 0) return cacheResult({-1, -1});
            const QChar ch = text.at(i);
            const QChar next = i + 1 < text.size() ? text.at(i + 1) : QChar{};
            if (opener >= 0) {
                if (ch == QLatin1Char('*') && next == QLatin1Char('/')) {
                    const int after = position + 2;
                    if (opener <= start && end <= after && (selected || start < after))
                        return cacheResult({opener, after});
                    opener = -1;
                    ++i;
                }
            } else if (!quote.isNull()) {
                if (ch == quote) {
                    if (next == quote) ++i;
                    else quote = QChar{};
                }
            } else if (ch == QLatin1Char('\'') || ch == QLatin1Char('"')) {
                quote = ch;
            } else if (ch == QLatin1Char('-') && next == QLatin1Char('-')) {
                break;
            } else if (ch == QLatin1Char('/') && next == QLatin1Char('*')) {
                opener = position;
                ++i;
            }
        }
        if (opener < 0 && base + text.size() >= start) break;
    }
    return cacheResult({-1, -1});
}

bool SqlEditor::canUncommentSelection() const {
    return !isReadOnly() && selectedBlockComment().first >= 0;
}

void SqlEditor::commentSelection() {
    if (!canCommentSelection()) return;
    const auto [start, end] = selectionRange();
    replaceTextRange(start, end, QStringLiteral("/*") + textRange(start, end) + QStringLiteral("*/"));
    selectTextRange(start, end + 4);
}

void SqlEditor::uncommentSelection() {
    if (isReadOnly()) return;
    const bool selected = cursorOffset() != selectionAnchor();
    const int cursor = cursorOffset();
    const auto [start, end] = selectedBlockComment();
    if (start < 0) return;
    replaceTextRange(start, end, textRange(start + 2, end - 2));
    if (selected) selectTextRange(start, end - 4);
    else {
        const int offset = qBound(start, cursor - 2, end - 4);
        selectTextRange(offset, offset);
    }
}

void SqlEditor::insertSnippet(const QString& sql, const QString& placeholder) {
    if (isReadOnly() || !isEnabled() || sql.isEmpty()) return;
    const auto [start, end] = selectionRange();
    const auto [row, column] = lineColumnAt(start);
    const QString line = lineText(row);
    int indentLength = 0;
    while (indentLength < column && indentLength < line.size()
            && (line.at(indentLength) == QLatin1Char(' ') || line.at(indentLength) == QLatin1Char('\t'))) {
        ++indentLength;
    }
    QString text = sql;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    text.replace(QStringLiteral("\n"), QStringLiteral("\n") + line.left(indentLength));
    replaceTextRange(start, end, text);
    const int offset = placeholder.isEmpty() ? -1 : text.indexOf(placeholder);
    if (offset >= 0) selectTextRange(start + offset, start + offset + placeholder.size());
    setFocus(Qt::OtherFocusReason);
    ensureCursorVisible();
}

void SqlEditor::populateSnippetMenu(QMenu* menu, int position) {
    // clear() removes actions but leaves the owned submenus alive.
    const auto categories = menu->findChildren<QMenu*>(QString(), Qt::FindDirectChildrenOnly);
    qDeleteAll(categories);
    menu->clear();
    menu->setToolTipsVisible(true);
    int anchor = selectionAnchor();
    int caret = cursorOffset();
    if (position >= 0 && (anchor == caret || position < qMin(anchor, caret)
            || position > qMax(anchor, caret))) anchor = caret = position;
    const int revision = textRevision();
    QMenu* category = nullptr;
    QString categoryName;
    for (const auto& snippet : builtInSnippets()) {
        if (categoryName != snippet.category) {
            categoryName = snippet.category;
            category = menu->addMenu(categoryName);
            category->setToolTipsVisible(true);
        }
        auto* action = category->addAction(snippet.name);
        action->setObjectName(snippet.id);
        action->setToolTip(snippet.sql);
        action->setEnabled(!isReadOnly() && isEnabled());
        connect(action, &QAction::triggered, this, [this, anchor, caret, revision, snippet]() {
            if (isReadOnly() || !isEnabled() || textRevision() != revision) return;
            selectTextRange(anchor, caret);
            insertSnippet(snippet.sql, snippet.placeholder);
        });
    }
}

void SqlEditor::contextMenuEvent(QContextMenuEvent* event) {
    const int position = event->reason() == QContextMenuEvent::Keyboard
        ? cursorOffset() : cursorForPosition(event->pos()).position();
    showEditorContextMenu(position, event->globalPos());
}

void SqlEditor::showEditorContextMenu(int position, const QPoint& global) {
    QMenu* menu = native_ ? new QMenu(this) : createStandardContextMenu();
    const QStringList parts = objectReferenceAtPosition(position, true, true);
    menu->addSeparator();
    QAction* definition = menu->addAction(QStringLiteral("转到定义"));
    definition->setObjectName(QStringLiteral("goToDefinition"));
    definition->setShortcut(QKeySequence(Qt::Key_F12));
    definition->setEnabled(!parts.isEmpty());
    connect(definition, &QAction::triggered, this, [this, position]() { goToDefinition(position); });
    if (objectNavigationEnabled_) {
        menu->addSeparator();
        QAction* open = menu->addAction(QStringLiteral("打开对象"));
        open->setObjectName(QStringLiteral("openReferencedObject"));
        open->setEnabled(!parts.isEmpty());
        connect(open, &QAction::triggered, this, [this, parts]() {
            emit objectNavigationRequested(parts);
        });
    }
    menu->addSeparator();
    auto* keyword = menu->addAction(QStringLiteral("@关键字"));
    keyword->setObjectName(QStringLiteral("toggleKeywordQuotes"));
    auto [start, end] = selectionRange();
    keyword->setEnabled(!isReadOnly() && !keywordReplacement(*this, start, end).isEmpty());
    connect(keyword, &QAction::triggered, this, [this] {
        auto [first, last] = selectionRange();
        const QString replacement = keywordReplacement(*this, first, last);
        if (isReadOnly() || replacement.isEmpty()) return;
        replaceTextRange(first, last, replacement);
        selectTextRange(first + replacement.size(), first);
    });
    QAction* comment = menu->addAction(QStringLiteral("注释选区"));
    comment->setToolTip(QStringLiteral("使用 /* 和 */ 注释当前选区"));
    comment->setEnabled(canCommentSelection());
    connect(comment, &QAction::triggered, this, &SqlEditor::commentSelection);
    QAction* uncomment = menu->addAction(QStringLiteral("取消块注释"));
    uncomment->setToolTip(QStringLiteral("移除光标所在或当前选区外层的 /* 和 */"));
    uncomment->setEnabled(canUncommentSelection());
    connect(uncomment, &QAction::triggered, this, &SqlEditor::uncommentSelection);
    menu->addSeparator();
    auto* snippets = menu->addMenu(QStringLiteral("代码片段"));
    snippets->setObjectName(QStringLiteral("editorSnippetContextMenu"));
    snippets->setEnabled(!isReadOnly() && isEnabled());
    populateSnippetMenu(snippets, position);
    if (native_ && TextTransformMenu::writable(this)) {
        menu->setProperty("textTransformHookInstalled", true);
        auto* transformations = menu->addMenu(QStringLiteral("文本转换"));
        transformations->setObjectName(QStringLiteral("textTransformMenu"));
        auto [first, last] = selectionRange();
        if (first == last) {
            const auto [row, column] = lineColumnAt(first);
            const auto [local, length] = TextTransformMenu::identifierRange(lineText(row), column);
            first = offsetAtLineColumn(row, local);
            last = first + length;
        }
        const int revision = textRevision();
        const bool backward = selectionAnchor() > cursorOffset();
        const QString text = textRange(first, last);
        for (const auto& option : TextTransformMenu::conversionActions) {
            auto* action = transformations->addAction(QString::fromUtf8(option.label));
            action->setObjectName(QStringLiteral("textTransform_") + QString::fromLatin1(option.id));
            const QString replacement = TextTransform::convert(text, option.style);
            action->setEnabled(!isReadOnly() && !text.isEmpty() && replacement != text);
            connect(action, &QAction::triggered, this, [this, first, last, revision, backward, replacement] {
                if (isReadOnly() || revision != textRevision()) return;
                const QPoint scroll = scrollPosition();
                replaceTextRange(first, last, replacement);
                const int end = first + replacement.size();
                selectTextRange(backward ? end : first, backward ? first : end);
                restoreScrollPosition(scroll);
            });
        }
    }
    emit contextMenuAboutToShow(menu, position);
    menu->exec(global);
    delete menu;
}

void SqlEditor::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_F12 && event->modifiers() == Qt::NoModifier) {
        goToDefinition();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_G
            && (event->modifiers() == Qt::ControlModifier
                || event->modifiers() == Qt::MetaModifier)) {
        bool accepted = false;
        const int currentLine = lineColumnAt(cursorOffset()).first + 1;
        const int line = QInputDialog::getInt(this, QStringLiteral("跳转到行"),
            QStringLiteral("行号（1–%1）：").arg(blockCount()), currentLine,
            1, qMax(1, blockCount()), 1, &accepted);
        if (accepted) (void)goToLine(line);
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        completionTimer_->stop();
        setProperty("completionDismissed", true);
        completer_->popup()->hide();
        QToolTip::hideText();
        event->accept();
        return;
    }
    if (completer_->popup()->isVisible()
        && (event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return
            || event->key() == Qt::Key_Escape || event->key() == Qt::Key_Tab)) {
        event->ignore();
        return;
    }
    if (native_) { event->ignore(); return; }
    QPlainTextEdit::keyPressEvent(event);
    handleCompletionInput(event->text(), event->key());
}

void SqlEditor::handleCompletionInput(const QString& input, int key) {
    if (input == QStringLiteral(".")
        || (!input.isEmpty() && (input.front().isLetterOrNumber()
            || input.front() == QLatin1Char('_')))) {
        setProperty("completionDismissed", false);
        completionTimer_->start(input == QStringLiteral(".") ? 0 : 120);
    } else if (key == Qt::Key_Backspace || key == Qt::Key_Delete) {
        completionTimer_->start();
    }
    if (input == QStringLiteral("(") || input == QStringLiteral(",")) {
        (void)LanguageServerClient::instance()->requestSignatureHelp(this);
    }
}

bool SqlEditor::eventFilter(QObject* watched, QEvent* event) {
    if (watched == completer_->popup() && event->type() == QEvent::KeyPress
            && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        completionTimer_->stop();
        setProperty("completionDismissed", true);
        QToolTip::hideText();
    }
    return QPlainTextEdit::eventFilter(watched, event);
}

void SqlEditor::goToDefinition(int position, bool openObjectIfMissing) {
    int targetPosition = position >= 0 ? position : cursorOffset();
    const int maxPosition = qMax(0, textLength());
    targetPosition = qBound(0, targetPosition, maxPosition);
    if (objectReferenceAtPosition(targetPosition, false, false).isEmpty()
            && targetPosition > 0
            && !objectReferenceAtPosition(targetPosition - 1, false, false).isEmpty()) {
        --targetPosition;
    }
    if (position >= 0 || targetPosition != cursorOffset()) {
        selectTextRange(targetPosition, targetPosition);
    }
    completer_->popup()->hide();
    completionTimer_->stop();
    setProperty("completionDismissed", false);
    setFocus(Qt::ShortcutFocusReason);
    if (LanguageServerClient::instance()->requestDefinition(this, openObjectIfMissing)) return;
    const QStringList parts = objectReferenceAtPosition(cursorOffset(), true, true);
    if (openObjectIfMissing && !parts.isEmpty()) emit objectNavigationRequested(parts);
    else showCompletionStatus(QStringLiteral("代码智能服务尚未就绪，请稍后重试。"));
}

void SqlEditor::revealCursorNearTop(int position) {
    if (native_) {
        if (position >= 0)
            native_->send(SCI_SETEMPTYSELECTION, native_->byteAt(qMin(position, textLength())));
        const auto line = native_->send(SCI_LINEFROMPOSITION, native_->send(SCI_GETCURRENTPOS));
        const auto row = native_->send(SCI_VISIBLEFROMDOCLINE, line);
        const auto top = qMax<qintptr>(0, row - native_->send(SCI_LINESONSCREEN) / 5);
        if (native_->send(SCI_GETWRAPMODE) == SC_WRAP_NONE) {
            if (top != native_->send(SCI_GETFIRSTVISIBLELINE))
                native_->send(SCI_SETFIRSTVISIBLELINE, top);
        } else {
            // Retain the top document line when pending wrapping changes display rows.
            const auto topLine = native_->send(SCI_DOCLINEFROMVISIBLE, top);
            native_->send(SCI_SCROLLVERTICAL, topLine,
                top - native_->send(SCI_VISIBLEFROMDOCLINE, topLine));
        }
        ensureCursorVisible();
        return;
    }
    if (position >= 0) selectTextRange(position, position);
    ensureCursorVisible();
    const int desiredTop = viewport()->height() / 5;
    auto* scroll = verticalScrollBar();
    for (int attempt = 0; attempt < 4; ++attempt) {
        const int delta = cursorRect().top() - desiredTop;
        const int lineHeight = qMax(1, cursorRect().height());
        if (qAbs(delta) <= lineHeight) break;
        const int oldValue = scroll->value();
        scroll->setValue(oldValue + qRound(qreal(delta) / lineHeight));
        if (scroll->value() == oldValue) break;
        if (qAbs(cursorRect().top() - desiredTop) >= qAbs(delta)) {
            scroll->setValue(oldValue);
            break;
        }
    }
}

bool SqlEditor::goToLine(int line) {
    if (line < 1 || line > blockCount()) return false;
    const int offset = offsetAtLineColumn(line - 1, 0);
    if (offset < 0) return false;
    selectTextRange(offset, offset, true);
    setFocus(Qt::ShortcutFocusReason);
    return true;
}

bool SqlEditor::hasTextAt(const QPoint& point) const {
    const QTextCursor cursor = cursorForPosition(point);
    const QTextBlock block = cursor.block();
    const QTextLayout* layout = block.layout();
    if (layout == nullptr || block.text().isEmpty()) return false;
    const QTextLine line = layout->lineForTextPosition(cursor.positionInBlock());
    return line.isValid() && line.naturalTextRect().translated(
        blockBoundingGeometry(block).translated(contentOffset()).topLeft()).contains(point);
}

void SqlEditor::mousePressEvent(QMouseEvent* event) {
    const QPoint point = event->position().toPoint();
    if (event->button() == Qt::LeftButton && event->modifiers() == Qt::NoModifier) {
        const bool hadExecution = executionStart_ >= 0 && executionLength_ > 0;
        executionStart_ = -1;
        executionLength_ = 0;
        mouseDragging_ = true;
        // Blank space must not retain a selection or start dragging the old one.
        if (!hasTextAt(point)) setTextCursor(cursorForPosition(point));
        if (hadExecution) updateExtraSelections();
    } else if (event->button() == Qt::LeftButton) {
        mouseDragging_ = true;
    }
    if (objectNavigationEnabled_ && event->button() == Qt::LeftButton
            && hasTextAt(point)
            && (event->modifiers().testFlag(Qt::ControlModifier)
                || event->modifiers().testFlag(Qt::MetaModifier))) {
        const int position = cursorForPosition(event->position().toPoint()).position();
        const QStringList parts = objectReferenceAtPosition(position, false, true);
        if (!parts.isEmpty()) {
            mouseDragging_ = false;
            goToDefinition(position, true);
            event->accept();
            return;
        }
    }
    QPlainTextEdit::mousePressEvent(event);
}

void SqlEditor::mouseReleaseEvent(QMouseEvent* event) {
    QPlainTextEdit::mouseReleaseEvent(event);
    if (event->button() == Qt::LeftButton && mouseDragging_) {
        mouseDragging_ = false;
        updateExtraSelections();
    }
}

void SqlEditor::focusInEvent(QFocusEvent* event) {
    QPlainTextEdit::focusInEvent(event);
    if (native_) native_->focus();
}

void SqlEditor::focusOutEvent(QFocusEvent* event) {
    QPlainTextEdit::focusOutEvent(event);
    if (mouseDragging_) {
        mouseDragging_ = false;
        updateExtraSelections();
    }
}

void SqlEditor::setObjectNavigationEnabled(bool enabled) {
    objectNavigationEnabled_ = enabled;
}

bool SqlEditor::event(QEvent* event) {
    if (objectNavigationEnabled_ && event->type() == QEvent::ToolTip) {
        auto* helpEvent = static_cast<QHelpEvent*>(event);
        const QTextCursor cursor = cursorForPosition(helpEvent->pos());
        if (hasTextAt(helpEvent->pos())
                && !objectReferenceAtPosition(cursor.position(), false, false).isEmpty()) {
            QToolTip::showText(helpEvent->globalPos(),
                QStringLiteral("F12 转到定义；%1+单击优先定位当前源码定义，未找到时打开对象")
                    .arg(objectNavigationModifierName()), this,
                cursorRect(cursor));
        } else {
            QToolTip::hideText();
        }
        return true;
    }
    return QPlainTextEdit::event(event);
}

QStringList SqlEditor::objectReferenceAt(const QString& text, int position) {
    if (position < 0 || position >= text.size()) return {};
    const qsizetype lineStart = text.lastIndexOf(QLatin1Char('\n'), position) + 1;
    qsizetype lineEnd = text.indexOf(QLatin1Char('\n'), position);
    if (lineEnd < 0) lineEnd = text.size();
    const qsizetype localPosition = position - lineStart;
    if (localPosition < 0 || localPosition >= lineEnd - lineStart) return {};

    static const QString identifier =
        QStringLiteral("(?:\"(?:[^\"]|\"\")+\"|[\\p{L}_][\\p{L}\\p{N}_$#]*)");
    static const QRegularExpression reference(
        QStringLiteral("%1(?:\\s*\\.\\s*%1){0,2}").arg(identifier),
        QRegularExpression::UseUnicodePropertiesOption);
    const QStringView lineView = QStringView(text).sliced(lineStart, lineEnd - lineStart);
    auto matches = reference.globalMatchView(lineView);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        if (localPosition < match.capturedStart() || localPosition >= match.capturedEnd()) continue;

        QStringList parts;
        QString current;
        bool quoted = false;
        const QStringView value = match.capturedView();
        for (qsizetype index = 0; index < value.size(); ++index) {
            const QChar character = value.at(index);
            if (character == QLatin1Char('"')) {
                if (quoted && index + 1 < value.size()
                        && value.at(index + 1) == QLatin1Char('"')) {
                    current += QLatin1Char('"');
                    ++index;
                } else {
                    quoted = !quoted;
                }
            } else if (!quoted && character == QLatin1Char('.')) {
                parts.append(current.trimmed());
                current.clear();
            } else {
                current += character;
            }
        }
        parts.append(current.trimmed());
        parts.removeAll(QString());
        return parts;
    }
    return {};
}

QStringList SqlEditor::objectReferenceAtPosition(
        int position, bool preferSelection, bool allowTrailingEdge) const {
    const int targetPosition = position < 0 ? cursorOffset() : position;
    const auto [selStart, selEnd] = selectionRange();
    if (preferSelection && selStart != selEnd) {
        const bool withinSelection = position < 0
            || (targetPosition >= selStart && targetPosition <= selEnd);
        if (withinSelection && selEnd - selStart <= 256) {
            const QString selected = textRange(selStart, selEnd).trimmed();
            if (!selected.isEmpty() && !selected.contains(QChar::ParagraphSeparator)
                    && !selected.contains(QLatin1Char('\n'))) {
                const QStringList selectedParts = objectReferenceAt(selected, 0);
                if (!selectedParts.isEmpty() && objectReferenceAt(selected, selected.size() - 1) == selectedParts) {
                    return selectedParts;
                }
            }
        }
    }
    if (targetPosition < 0 || targetPosition > textLength()) return {};
    const auto [line, localPos] = lineColumnAt(targetPosition);
    const QString lineText = this->lineText(line);
    QStringList parts = objectReferenceAt(lineText, localPos);
    if (parts.isEmpty() && allowTrailingEdge && localPos > 0 && localPos <= lineText.size()) {
        parts = objectReferenceAt(lineText, localPos - 1);
    }
    return parts;
}

QString SqlEditor::toPlainText() const {
    return native_ ? QString::fromUtf8(textUtf8()) : QPlainTextEdit::toPlainText();
}

QByteArray SqlEditor::textUtf8() const {
    return native_ ? native_->bytes(0, native_->send(SCI_GETLENGTH))
                   : QPlainTextEdit::toPlainText().toUtf8();
}

void SqlEditor::setPlainText(const QString& source) {
    if (!native_) { QPlainTextEdit::setPlainText(source); return; }
    const int before = textLength();
    QString text = source;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    const QByteArray utf8 = text.toUtf8();
    nativeStyleTimer_->stop();
    pendingStylePosition_ = 0;
    nativeReset_ = true;
    const bool readOnly = isReadOnly();
    native_->send(SCI_SETREADONLY, 0);
    native_->send(SCI_SETUNDOCOLLECTION, 0);
    native_->send(SCI_CLEARALL);
    native_->send(SCI_ADDTEXT, utf8.size(), reinterpret_cast<qintptr>(utf8.constData()));
    native_->send(SCI_EMPTYUNDOBUFFER);
    native_->send(SCI_SETUNDOCOLLECTION, 1);
    native_->send(SCI_SETSEL, 0, 0);
    native_->send(SCI_SETXOFFSET, 0);
    native_->send(SCI_SETREADONLY, readOnly);
    nativeForcedModified_ = false;
    native_->send(SCI_SETSAVEPOINT);
    nativeReset_ = false;
    ++nativeRevision_;
    native_->setVisible(!text.isEmpty() || placeholderText().isEmpty());
    emit textEdited(0, before, text.size(), text);
    emit textChanged();
    emit textModificationChanged(false);
    handleScintillaNotification(SCN_UPDATEUI, 0, 0, 0, nullptr, 0, SC_UPDATE_CONTENT | SC_UPDATE_SELECTION);
}

void SqlEditor::prepareHiddenSource() {
    if (!native_ || isVisible()) return;
    const int revision = textRevision();
    // Prime the first viewport in a bounded idle slice. Normal styling resumes
    // from this point when the tab is shown or the user scrolls.
    QTimer::singleShot(45, this, [this, revision] {
        if (isVisible() || textRevision() != revision || blockCount() <= 1) return;
        const int end = native_->send(SCI_POSITIONFROMLINE, qMin(80, blockCount() - 1));
        queueScintillaStyling(end);
    });
}

void SqlEditor::appendPlainText(const QString& text) {
    if (!native_) { QPlainTextEdit::appendPlainText(text); return; }
    const int end = textLength();
    replaceTextRange(end, end, end == 0 ? text : QLatin1Char('\n') + text);
}

void SqlEditor::insertPlainText(const QString& text) {
    if (!native_) { QPlainTextEdit::insertPlainText(text); return; }
    const auto range = selectionRange();
    replaceTextRange(range.first, range.second, text);
}

void SqlEditor::setReadOnly(bool readOnly) {
    QPlainTextEdit::setReadOnly(readOnly);
    if (native_) native_->send(SCI_SETREADONLY, readOnly);
}

void SqlEditor::setPlaceholderText(const QString& text) {
    QPlainTextEdit::setPlaceholderText(text);
    if (native_) native_->setVisible(text.isEmpty() || textLength() > 0);
}

void SqlEditor::setLineWrapMode(LineWrapMode mode) {
    QPlainTextEdit::setLineWrapMode(mode);
    if (native_) native_->send(SCI_SETWRAPMODE, mode == NoWrap ? SC_WRAP_NONE : SC_WRAP_WORD);
}

int SqlEditor::blockCount() const {
    return native_ ? native_->send(SCI_GETLINECOUNT) : QPlainTextEdit::blockCount();
}

QRect SqlEditor::cursorRect() const {
    return native_ ? native_->cursorRect() : QPlainTextEdit::cursorRect();
}

bool SqlEditor::hasEditorFocus() const {
    return hasFocus() || (native_ && native_->hasFocus());
}

bool SqlEditor::isSelectingWithMouse() const {
    return native_ ? native_->isSelectingWithMouse() : mouseDragging_;
}

bool SqlEditor::canUndoText() const {
    return native_ ? native_->send(SCI_CANUNDO) != 0 : document()->isUndoAvailable();
}

bool SqlEditor::canRedoText() const {
    return native_ ? native_->send(SCI_CANREDO) != 0 : document()->isRedoAvailable();
}

void SqlEditor::undo() {
    if (native_) native_->send(SCI_UNDO);
    else QPlainTextEdit::undo();
}

void SqlEditor::redo() {
    if (native_) native_->send(SCI_REDO);
    else QPlainTextEdit::redo();
}

int SqlEditor::selectionAnchor() const {
    return native_ ? native_->offsetAt(native_->send(SCI_GETANCHOR)) : textCursor().anchor();
}

QPair<int, int> SqlEditor::selectionRange() const {
    if (!native_) return {textCursor().selectionStart(), textCursor().selectionEnd()};
    return {native_->offsetAt(native_->send(SCI_GETSELECTIONSTART)),
        native_->offsetAt(native_->send(SCI_GETSELECTIONEND))};
}

QPair<int, int> SqlEditor::lineColumnAt(int offset) const {
    if (native_) {
        const int line = native_->send(SCI_LINEFROMINDEXPOSITION, qBound(0, offset, textLength()),
            SC_LINECHARACTERINDEX_UTF16);
        return {line, offset - native_->send(SCI_INDEXPOSITIONFROMLINE, line, SC_LINECHARACTERINDEX_UTF16)};
    }
    const auto block = document()->findBlock(qBound(0, offset, textLength()));
    return {block.blockNumber(), offset - block.position()};
}

QPair<int, int> SqlEditor::cursorLineColumn() const {
    if (native_) {
        const auto caret = native_->send(SCI_GETCURRENTPOS);
        const auto line = native_->send(SCI_LINEFROMPOSITION, caret);
        const auto start = native_->send(SCI_POSITIONFROMLINE, line);
        return {static_cast<int>(line), static_cast<int>(native_->send(SCI_COUNTCODEUNITS, start, caret))};
    }
    const auto cursor = textCursor();
    return {cursor.blockNumber(), cursor.positionInBlock()};
}

QString SqlEditor::lineText(int line) const {
    if (line < 0 || line >= blockCount()) return {};
    if (!native_) return document()->findBlockByNumber(line).text();
    return QString::fromUtf8(native_->bytes(native_->send(SCI_POSITIONFROMLINE, line),
        native_->send(SCI_GETLINEENDPOSITION, line)));
}

int SqlEditor::clampedLineOffset(int line, int column) const {
    line = qBound(0, line, blockCount() - 1);
    if (native_) {
        const auto start = native_->send(SCI_POSITIONFROMLINE, line);
        const auto end = native_->send(SCI_GETLINEENDPOSITION, line);
        const auto length = native_->send(SCI_COUNTCODEUNITS, start, end);
        return native_->send(SCI_INDEXPOSITIONFROMLINE, line, SC_LINECHARACTERINDEX_UTF16)
            + std::clamp<qintptr>(column, 0, length);
    }
    return offsetAtLineColumn(line, qBound(0, column, static_cast<int>(lineText(line).size())));
}

int SqlEditor::textRevision() const {
    return native_ ? nativeRevision_ : document()->revision();
}

QPoint SqlEditor::scrollPosition() const {
    if (native_) return QPoint(native_->send(SCI_GETXOFFSET), native_->send(SCI_GETFIRSTVISIBLELINE));
    return QPoint(horizontalScrollBar()->value(), verticalScrollBar()->value());
}

void SqlEditor::restoreScrollPosition(const QPoint& position) {
    if (native_) {
        native_->send(SCI_SETXOFFSET, position.x());
        native_->send(SCI_SETFIRSTVISIBLELINE, position.y());
    } else {
        horizontalScrollBar()->setValue(position.x());
        verticalScrollBar()->setValue(position.y());
    }
}

void SqlEditor::ensureCursorVisible() {
    if (native_) native_->send(SCI_SCROLLCARET);
    else QPlainTextEdit::ensureCursorVisible();
}

void SqlEditor::centerCursor() {
    if (native_) {
        ensureCursorVisible();
        const int line = native_->send(SCI_LINEFROMPOSITION, native_->send(SCI_GETCURRENTPOS));
        const int visible = native_->send(SCI_VISIBLEFROMDOCLINE, line);
        native_->send(SCI_SETFIRSTVISIBLELINE, qMax<qintptr>(0, visible - native_->send(SCI_LINESONSCREEN) / 2));
    } else QPlainTextEdit::centerCursor();
}

namespace {
constexpr int BreakpointMarker = 0;
constexpr int DebugLineMarker = 1;
constexpr int ExecutionIndicator = 0;
constexpr int DiagnosticIndicator = 1;

int scintillaColor(QColor color) {
    return color.red() | (color.green() << 8) | (color.blue() << 16);
}
}

void SqlEditor::applyScintillaAppearance() {
    const auto color = [this](QPalette::ColorRole role) { return scintillaColor(palette().color(role)); };
    const QByteArray family = font().family().toUtf8();
    native_->send(SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<qintptr>(family.constData()));
    const qreal pointSize = font().pixelSize() > 0
        ? font().pixelSize() * 72.0 / qMax(1, logicalDpiY()) : font().pointSizeF();
    native_->send(SCI_STYLESETSIZEFRACTIONAL, STYLE_DEFAULT,
        qRound(qMax<qreal>(1, pointSize) * SC_FONT_SIZE_MULTIPLIER));
    native_->send(SCI_STYLESETFORE, STYLE_DEFAULT, color(QPalette::Text));
    native_->send(SCI_STYLESETBACK, STYLE_DEFAULT, color(QPalette::Base));
    native_->send(SCI_STYLECLEARALL);
    native_->send(SCI_STYLESETFORE, STYLE_LINENUMBER, color(QPalette::Mid));
    native_->send(SCI_STYLESETBACK, STYLE_LINENUMBER, color(QPalette::AlternateBase));
    native_->send(SCI_STYLESETFORE, STYLE_BRACELIGHT, color(QPalette::HighlightedText));
    native_->send(SCI_STYLESETBACK, STYLE_BRACELIGHT, color(QPalette::Highlight));
    const auto formats = syntaxHighlighter_->formats();
    for (size_t i = 0; i < formats.size(); ++i) {
        const auto& format = formats[i];
        native_->send(SCI_STYLESETFORE, i + 1, scintillaColor(format.foreground().color()));
        native_->send(SCI_STYLESETBOLD, i + 1, format.fontWeight() >= QFont::Bold);
        native_->send(SCI_STYLESETITALIC, i + 1, format.fontItalic());
    }
    native_->send(SCI_SETCARETFORE, color(QPalette::Text));
    native_->send(SCI_SETCARETLINEBACK, color(QPalette::AlternateBase));
    native_->send(SCI_SETSELFORE, 1, color(QPalette::HighlightedText));
    native_->send(SCI_SETSELBACK, 1, color(QPalette::Highlight));
    native_->send(SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
    native_->send(SCI_SETMARGINMASKN, 0, 0);
    native_->send(SCI_SETMARGINSENSITIVEN, 0, 1);
    native_->send(SCI_SETMARGINTYPEN, 1, SC_MARGIN_SYMBOL);
    native_->send(SCI_SETMARGINMASKN, 1, 1 << BreakpointMarker);
    native_->send(SCI_SETMARGINSENSITIVEN, 1, 1);
    native_->send(SCI_SETMARGINWIDTHN, 2, 0);
    native_->send(SCI_MARKERDEFINE, BreakpointMarker, SC_MARK_CIRCLE);
    native_->send(SCI_MARKERSETBACK, BreakpointMarker, scintillaColor(Theme::semanticColor(Theme::SemanticColor::Danger, palette())));
    native_->send(SCI_MARKERDEFINE, DebugLineMarker, SC_MARK_BACKGROUND);
    native_->send(SCI_MARKERSETBACK, DebugLineMarker, color(QPalette::Highlight));
    native_->send(SCI_MARKERSETALPHA, DebugLineMarker, 45);
    native_->send(SCI_INDICSETSTYLE, ExecutionIndicator, INDIC_STRAIGHTBOX);
    native_->send(SCI_INDICSETFORE, ExecutionIndicator, color(QPalette::Highlight));
    native_->send(SCI_INDICSETSTYLE, DiagnosticIndicator, INDIC_SQUIGGLE);
    native_->send(SCI_INDICSETFORE, DiagnosticIndicator,
        scintillaColor(Theme::semanticColor(Theme::SemanticColor::Danger, palette())));
    native_->send(SCI_CLEARDOCUMENTSTYLE);
    updateScintillaMarkers();
    updateScintillaHighlights();
}

void SqlEditor::queueScintillaStyling(int through) {
    pendingStylePosition_ = qMax(pendingStylePosition_, through);
    if (nativeStyleTimer_ && !nativeStyleTimer_->isActive()) nativeStyleTimer_->start();
}

void SqlEditor::processScintillaStyling() {
    const int through = qMin(pendingStylePosition_, static_cast<int>(native_->send(SCI_GETLENGTH)));
    const int before = native_->send(SCI_GETENDSTYLED);
    if (before < through) {
        styleScintillaThrough(through, 48);
        const int after = native_->send(SCI_GETENDSTYLED);
        if (after > before && after < through) {
            nativeStyleTimer_->start();
            return;
        }
    }
    pendingStylePosition_ = 0;
}

void SqlEditor::styleScintillaThrough(int byte, int lineBudget) const {
    const int start = native_->send(SCI_LINEFROMPOSITION, native_->send(SCI_GETENDSTYLED));
    const int end = native_->send(SCI_LINEFROMPOSITION, byte);
    if (start > end) return;
    const int lineCount = blockCount();
    const int stop = lineBudget > 0 ? qMin(lineCount, start + lineBudget) : lineCount;
    int state = start == 0 ? 0 : native_->send(SCI_GETLINESTATE, start - 1);
    QElapsedTimer elapsed;
    if (lineBudget > 0) elapsed.start();
    for (int line = start; line < stop; ++line) {
        if (line != start && lineBudget > 0 && elapsed.elapsed() >= 3) break;
        const int begin = native_->send(SCI_POSITIONFROMLINE, line);
        const int limit = line + 1 < lineCount ? static_cast<int>(native_->send(SCI_POSITIONFROMLINE, line + 1))
            : static_cast<int>(native_->send(SCI_GETLENGTH));
        const QString text = lineText(line);
        QByteArray styles(limit - begin, 0);
        // Each character contributes once to this UTF-16 -> UTF-8 byte map.
        QVector<int> byteOffsets(text.size() + 1);
        int current = 0;
        for (qsizetype i = 0; i < text.size(); ++i) {
            const QChar ch = text[i];
            byteOffsets[i] = current;
            if (ch.isHighSurrogate() && i + 1 < text.size() && text[i + 1].isLowSurrogate()) {
                byteOffsets[++i] = current;
                current += 4;
            } else current += ch.unicode() < 0x80 ? 1 : ch.unicode() < 0x800 ? 2 : 3;
        }
        byteOffsets.last() = current;
        const int previous = native_->send(SCI_GETLINESTATE, line);
        state = syntaxHighlighter_->styleLine(text, state,
            [&](int position, int length, const QTextCharFormat& format) {
                std::fill(styles.begin() + byteOffsets[position],
                    styles.begin() + byteOffsets[position + length], syntaxHighlighter_->nativeStyle(format));
            });
        native_->send(SCI_SETLINESTATE, line, state);
        native_->send(SCI_STARTSTYLING, begin);
        if (!styles.isEmpty())
            native_->send(SCI_SETSTYLINGEX, styles.size(), reinterpret_cast<qintptr>(styles.constData()));
        if (line >= end && state == previous) break;
    }
}

void SqlEditor::updateScintillaMarkers() {
    const QByteArray digits = QByteArray::number(blockCount()) + "00";
    native_->send(SCI_SETMARGINWIDTHN, 0, native_->send(SCI_TEXTWIDTH, STYLE_LINENUMBER,
        reinterpret_cast<qintptr>(digits.constData())));
    native_->send(SCI_SETMARGINWIDTHN, 1, qRound(15 * devicePixelRatioF()));
    native_->send(SCI_MARKERDELETEALL, BreakpointMarker);
    native_->send(SCI_MARKERDELETEALL, DebugLineMarker);
    for (int line : breakpointLines_)
        if (line > 0 && line <= blockCount()) native_->send(SCI_MARKERADD, line - 1, BreakpointMarker);
    if (debugLine_ > 0 && debugLine_ <= blockCount())
        native_->send(SCI_MARKERADD, debugLine_ - 1, DebugLineMarker);
}

void SqlEditor::updateScintillaHighlights() {
    for (const auto& range : {std::make_tuple(ExecutionIndicator, executionStart_, executionLength_),
            std::make_tuple(DiagnosticIndicator, diagnosticStart_, diagnosticLength_)}) {
        const auto [indicator, start, length] = range;
        native_->send(SCI_SETINDICATORCURRENT, indicator);
        native_->send(SCI_INDICATORCLEARRANGE, 0, native_->send(SCI_GETLENGTH));
        if (start < 0 || length <= 0) continue;
        const int from = native_->byteAt(qBound(0, start, textLength()));
        const int to = native_->byteAt(qBound(0, start + length, textLength()));
        if (to > from) native_->send(SCI_INDICATORFILLRANGE, from, to - from);
    }
}

void SqlEditor::handleScintillaNotification(unsigned code, int modifications, qintptr position,
        qintptr length, const char* text, int margin, int updated) {
    if (!native_ || nativeReset_) return;
    if (code == SCN_MODIFIED && (modifications & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT))) {
        const QString editedText = QString::fromUtf8(text, length);
        const int units = editedText.size();
        const int offset = native_->offsetAt(position);
        ++nativeRevision_;
        commentAnchor_ = -1;
        blockCommentRevision_ = -1;
        emit textEdited(offset, modifications & SC_MOD_DELETETEXT ? units : 0,
            modifications & SC_MOD_INSERTTEXT ? units : 0,
            modifications & SC_MOD_INSERTTEXT ? editedText : QString{});
        clearDiagnostic();
        emit textChanged();
    } else if (code == SCN_STYLENEEDED && syntaxHighlighter_) {
        queueScintillaStyling(position);
    } else if (code == SCN_MARGINCLICK && (margin == 0 || margin == 1)) {
        emit lineNumberClicked(native_->send(SCI_LINEFROMPOSITION, position) + 1);
    } else if (code == SCN_SAVEPOINTLEFT || code == SCN_SAVEPOINTREACHED) {
        emit textModificationChanged(isTextModified());
    } else if (code == SCN_UPDATEUI && (updated & (SC_UPDATE_CONTENT | SC_UPDATE_SELECTION))) {
        const bool canUndo = canUndoText(), canRedo = canRedoText();
        if (nativeUndoAvailable_ != canUndo) emit undoAvailable(nativeUndoAvailable_ = canUndo);
        if (nativeRedoAvailable_ != canRedo) emit redoAvailable(nativeRedoAvailable_ = canRedo);
        const int caret = native_->send(SCI_GETCURRENTPOS);
        const int anchor = native_->send(SCI_GETANCHOR);
        if (caret != nativeLastCursor_ || anchor != nativeLastAnchor_) {
            if (anchor != caret || nativeLastAnchor_ != nativeLastCursor_) emit selectionChanged();
            if (caret != nativeLastCursor_) emit cursorPositionChanged();
            nativeLastCursor_ = caret;
            nativeLastAnchor_ = anchor;
        }
        if (anchor == caret) nativeBraceTimer_->start();
        else {
            nativeBraceTimer_->stop();
            native_->send(SCI_BRACEHIGHLIGHT, -1, -1);
        }
    }
}

void SqlEditor::updateScintillaBraceMatch() {
    const int caret = native_->send(SCI_GETCURRENTPOS);
    if (caret != native_->send(SCI_GETANCHOR)) return;
    const int previous = native_->send(SCI_POSITIONBEFORE, caret);
    const auto character = [this](int byte) { return static_cast<char>(native_->send(SCI_GETCHARAT, byte)); };
    const auto bracket = [](char ch) { return ch != 0 && strchr("()[]{}", ch) != nullptr; };
    const int at = bracket(character(previous)) ? previous : bracket(character(caret)) ? caret : -1;
    const int match = at < 0 ? -1 : native_->send(SCI_BRACEMATCH, at);
    native_->send(SCI_BRACEHIGHLIGHT, match < 0 ? -1 : at, match);
}

int SqlEditor::textLength() const {
    if (native_) return native_->offsetAt(native_->send(SCI_GETLENGTH));
    return document()->characterCount() - 1;
}

QString SqlEditor::textRange(int start, int end) const {
    start = qBound(0, start, textLength());
    end = qBound(start, end, textLength());
    if (start == end) return {};
    if (native_) return QString::fromUtf8(native_->bytes(native_->byteAt(start), native_->byteAt(end)));
    if (start == 0 && end == textLength()) return toPlainText();
    QTextCursor cursor(document());
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
    return cursor.selection().toPlainText();
}

int SqlEditor::cursorOffset() const {
    return native_ ? native_->offsetAt(native_->send(SCI_GETCURRENTPOS)) : textCursor().position();
}

int SqlEditor::offsetAtLineColumn(int line, int column) const {
    if (native_) {
        if (line < 0 || line >= blockCount() || column < 0) return -1;
        const int start = native_->send(SCI_POSITIONFROMLINE, line);
        const int end = native_->send(SCI_GETLINEENDPOSITION, line);
        if (column > native_->send(SCI_COUNTCODEUNITS, start, end)) return -1;
        return native_->send(SCI_INDEXPOSITIONFROMLINE, line, SC_LINECHARACTERINDEX_UTF16) + column;
    }
    const QTextBlock block = document()->findBlockByNumber(line);
    if (!block.isValid() || column < 0 || column >= block.length()) return -1;
    return block.position() + column;
}

bool SqlEditor::isTextModified() const {
    return native_ ? nativeForcedModified_ || native_->send(SCI_GETMODIFY) : document()->isModified();
}

void SqlEditor::setTextModified(bool modified) {
    if (!native_) { document()->setModified(modified); return; }
    if (isTextModified() == modified) return;
    nativeForcedModified_ = modified;
    if (!modified) native_->send(SCI_SETSAVEPOINT);
    emit textModificationChanged(modified);
}

void SqlEditor::selectTextRange(int start, int end, bool reveal) {
    if (native_) {
        native_->send(SCI_SETSEL, native_->byteAt(qBound(0, start, textLength())),
            native_->byteAt(qBound(0, end, textLength())));
        if (reveal) centerCursor();
        return;
    }
    QTextCursor cursor(document());
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
    setTextCursor(cursor);
    if (reveal) {
        ensureCursorVisible();
        centerCursor();
    }
}

void SqlEditor::replaceTextRange(int start, int end, const QString& text) {
    if (native_) {
        if (isReadOnly()) return;
        QString normalized = text;
        normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));
        const QByteArray content = normalized.toUtf8();
        const int from = native_->byteAt(qBound(0, start, textLength()));
        const int to = native_->byteAt(qBound(start, end, textLength()));
        native_->send(SCI_BEGINUNDOACTION);
        native_->send(SCI_SETTARGETRANGE, from, to);
        native_->send(SCI_REPLACETARGET, content.size(), reinterpret_cast<qintptr>(content.constData()));
        native_->send(SCI_ENDUNDOACTION);
        native_->send(SCI_SETSEL, from + content.size(), from + content.size());
        return;
    }
    QTextCursor cursor(document());
    cursor.beginEditBlock();
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
    cursor.insertText(text);
    cursor.endEditBlock();
    setTextCursor(cursor);
}

bool SqlEditor::hasUsableEditingArea() const {
    return isVisible()
        && width() >= 280
        && height() >= 180
        && viewport()->width() >= 240
        && viewport()->height() >= 150
        && (native_ || (lineNumberArea_ != nullptr && lineNumberArea_->isVisible()
            && lineNumberArea_->width() >= 24));
}

void SqlEditor::changeEvent(QEvent* event) {
    QPlainTextEdit::changeEvent(event);
    if (native_ && syntaxHighlighter_) {
        if (event->type() == QEvent::PaletteChange || event->type() == QEvent::FontChange) {
            syntaxHighlighter_->updatePalette(palette());
            applyScintillaAppearance();
        }
        return;
    }
    if (event->type() == QEvent::FontChange && lineNumberArea_ != nullptr) {
        updateLineNumberAreaWidth();
        lineNumberArea_->update();
    }
    if (event->type() == QEvent::PaletteChange) {
        if (syntaxHighlighter_ != nullptr) syntaxHighlighter_->updatePalette(palette());
        updateSelectionStyle();
        updateExtraSelections(true);
        lineNumberArea_->update();
    }
}

void SqlEditor::updateSelectionStyle() {
    const QColor selection =
        Theme::semanticColor(Theme::SemanticColor::Selection, palette());
    const QColor selectionText =
        Theme::semanticColor(Theme::SemanticColor::SelectionText, palette());
    const QColor inactive = Theme::HighContrast::active() ? selection
        : Theme::semanticColor(Theme::SemanticColor::AccentSurface, palette());
    const QColor inactiveText = Theme::HighContrast::active() ? selectionText
        : Theme::semanticColor(Theme::SemanticColor::Text, palette());
    QPalette editorPalette = palette();
    if (editorPalette.color(QPalette::Active, QPalette::Highlight) == selection
            && editorPalette.color(QPalette::Active, QPalette::HighlightedText)
                == selectionText
            && editorPalette.color(QPalette::Inactive, QPalette::Highlight) == inactive
            && editorPalette.color(QPalette::Inactive, QPalette::HighlightedText)
                == inactiveText) {
        return;
    }
    editorPalette.setColor(QPalette::Active, QPalette::Highlight, selection);
    editorPalette.setColor(QPalette::Active, QPalette::HighlightedText, selectionText);
    editorPalette.setColor(QPalette::Inactive, QPalette::Highlight, inactive);
    editorPalette.setColor(QPalette::Inactive, QPalette::HighlightedText, inactiveText);
    setPalette(editorPalette);
}

void SqlEditor::resizeEvent(QResizeEvent* event) {
    QPlainTextEdit::resizeEvent(event);
    if (native_) return;
    const QRect contents = contentsRect();
    lineNumberArea_->setGeometry(
        QRect(contents.left(), contents.top(), lineNumberAreaWidth(), contents.height()));
}

int SqlEditor::lineNumberAreaWidth() const {
    int digits = 1;
    for (int blocks = qMax(1, blockCount()); blocks >= 10; blocks /= 10) {
        ++digits;
    }
    const int markerWidth = breakpointLines_.isEmpty() && debugLine_ <= 0 ? 12 : 34;
    return qMax(markerWidth == 12 ? 32 : 54,
        markerWidth + fontMetrics().horizontalAdvance(QLatin1Char('9')) * digits);
}

void SqlEditor::updateLineNumberAreaWidth() {
    if (native_) return;
    const int width = lineNumberAreaWidth();
    if (width == cachedLineNumberWidth_) return;
    cachedLineNumberWidth_ = width;
    setViewportMargins(width, 0, 0, 0);
}

void SqlEditor::updateLineNumberArea(const QRect& rect, int dy) {
    if (native_) return;
    if (dy != 0) {
        lineNumberArea_->scroll(0, dy);
    } else {
        lineNumberArea_->update(0, rect.y(), lineNumberArea_->width(), rect.height());
    }

    if (rect.contains(viewport()->rect())) {
        updateLineNumberAreaWidth();
    }
}

void SqlEditor::updateLineNumberForBlock(int blockNumber) {
    if (native_) return;
    if (lineNumberArea_ == nullptr || blockNumber < 0) return;
    const QTextBlock block = document()->findBlockByNumber(blockNumber);
    if (!block.isValid() || !block.isVisible()) return;
    const QRectF geom = blockBoundingGeometry(block).translated(contentOffset());
    const int top = qFloor(geom.top());
    const int height = qCeil(geom.height()) + 2;
    if (top + height < 0 || top > lineNumberArea_->height()) return;
    lineNumberArea_->update(0, qMax(0, top - 1), lineNumberArea_->width(), height);
}

void SqlEditor::highlightCurrentLine() {
    updateExtraSelections();
}

void SqlEditor::setExecutionRange(int start, int length) {
    executionStart_ = qMax(0, start);
    executionLength_ = qMax(0, length);
    clearDiagnostic();
    if (native_) updateScintillaHighlights();
    else updateExtraSelections();
}

void SqlEditor::showDiagnostic(int position, int length, const QString& message) {
    diagnosticStart_ = qBound(0, position, textLength());
    diagnosticLength_ = qMax(1, length);
    diagnosticMessage_ = message;
    if (native_) {
        selectTextRange(diagnosticStart_, diagnosticStart_, true);
        updateScintillaHighlights();
        QToolTip::showText(viewport()->mapToGlobal(cursorRect().bottomLeft()), message, this);
        return;
    }
    QTextCursor cursor(document());
    cursor.setPosition(diagnosticStart_);
    setTextCursor(cursor);
    centerCursor();
    updateExtraSelections();
}

void SqlEditor::clearDiagnostic() {
    if (diagnosticStart_ < 0) return;
    diagnosticStart_ = -1;
    diagnosticLength_ = 0;
    diagnosticMessage_.clear();
    if (native_) updateScintillaHighlights();
    else updateExtraSelections();
}

void SqlEditor::setBreakpointLines(const QSet<int>& lines) {
    breakpointLines_ = lines;
    if (native_) { updateScintillaMarkers(); return; }
    updateLineNumberAreaWidth();
    lineNumberArea_->update();
}

void SqlEditor::setDebugLine(int line) {
    debugLine_ = qMax(0, line);
    if (native_) { updateScintillaMarkers(); return; }
    updateLineNumberAreaWidth();
    lineNumberArea_->update();
}

void SqlEditor::handleLineNumberClick(int y, const QPoint* menuPosition) {
    QTextBlock block = firstVisibleBlock();
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    while (block.isValid()) {
        const int bottom = top + qRound(blockBoundingRect(block).height());
        if (block.isVisible() && y >= top && y < bottom) {
            if (menuPosition) showEditorContextMenu(block.position(), *menuPosition);
            else emit lineNumberClicked(block.blockNumber() + 1);
            return;
        }
        block = block.next();
        top = bottom;
    }
    if (menuPosition) return;
    // The gutter continues below the document; clicking that area deselects too.
    QTextCursor cursor = textCursor();
    cursor.movePosition(QTextCursor::End);
    setTextCursor(cursor);
    executionStart_ = -1;
    executionLength_ = 0;
    updateExtraSelections();
    setFocus(Qt::MouseFocusReason);
}

namespace {
struct BlockBracket {
    int position = -1;
    QChar symbol;
};

// Extracts code-only brackets from a single block using the highlighter's
// previous block state (1=block comment, 2=single-quoted string, 3=quoted id).
QVector<BlockBracket> scanBlockBrackets(const QTextBlock& block) {
    QVector<BlockBracket> result;
    const QString text = block.text();
    const int base = block.position();
    const int prevState = block.previous().isValid() ? block.previous().userState() : 0;
    bool blockComment = prevState == 1;
    bool singleQuote = prevState == 2;
    bool quotedIdentifier = prevState == 3;
    for (int index = 0; index < text.size(); ++index) {
        const QChar current = text.at(index);
        const QChar next = index + 1 < text.size() ? text.at(index + 1) : QChar();
        if (blockComment) {
            if (current == QLatin1Char('*') && next == QLatin1Char('/')) {
                blockComment = false;
                ++index;
            }
            continue;
        }
        if (singleQuote) {
            if (current == QLatin1Char('\'') && next == QLatin1Char('\'')) ++index;
            else if (current == QLatin1Char('\'')) singleQuote = false;
            continue;
        }
        if (quotedIdentifier) {
            if (current == QLatin1Char('"') && next == QLatin1Char('"')) ++index;
            else if (current == QLatin1Char('"')) quotedIdentifier = false;
            continue;
        }
        if (current == QLatin1Char('-') && next == QLatin1Char('-')) break;
        if (current == QLatin1Char('/') && next == QLatin1Char('*')) {
            blockComment = true;
            ++index;
            continue;
        }
        if (current == QLatin1Char('\'')) {
            singleQuote = true;
            continue;
        }
        if (current == QLatin1Char('"')) {
            quotedIdentifier = true;
            continue;
        }
        if (current == QLatin1Char('(') || current == QLatin1Char(')')
                || current == QLatin1Char('[') || current == QLatin1Char(']')
                || current == QLatin1Char('{') || current == QLatin1Char('}')) {
            result.append({base + index, current});
        }
    }
    return result;
}

int findMatchingBracketLocal(const QTextDocument* document, int bracketPos) {
    constexpr int kMaxBlocks = 600;
    constexpr int kMaxChars = 32'768;
    const QTextBlock startBlock = document->findBlock(bracketPos);
    if (!startBlock.isValid()) return -1;
    const QVector<BlockBracket> startTokens = scanBlockBrackets(startBlock);
    int startIndex = -1;
    for (int i = 0; i < startTokens.size(); ++i) {
        if (startTokens.at(i).position == bracketPos) {
            startIndex = i;
            break;
        }
    }
    if (startIndex < 0) return -1;
    const QChar symbol = startTokens.at(startIndex).symbol;
    const bool forward = symbol == QLatin1Char('(')
        || symbol == QLatin1Char('[') || symbol == QLatin1Char('{');
    const QChar target = symbol == QLatin1Char('(') ? QLatin1Char(')')
        : symbol == QLatin1Char('[') ? QLatin1Char(']')
        : symbol == QLatin1Char('{') ? QLatin1Char('}')
        : symbol == QLatin1Char(')') ? QLatin1Char('(')
        : symbol == QLatin1Char(']') ? QLatin1Char('[') : QLatin1Char('{');
    int depth = 0;
    int scannedBlocks = 0;
    int scannedChars = 0;
    QTextBlock block = startBlock;
    while (block.isValid() && scannedBlocks < kMaxBlocks && scannedChars < kMaxChars) {
        const QVector<BlockBracket> tokens = block == startBlock
            ? startTokens : scanBlockBrackets(block);
        if (forward) {
            const int begin = block == startBlock ? startIndex : 0;
            for (int i = begin; i < tokens.size(); ++i) {
                if (tokens.at(i).symbol == symbol) ++depth;
                else if (tokens.at(i).symbol == target && --depth == 0) return tokens.at(i).position;
            }
            block = block.next();
        } else {
            const int begin = block == startBlock ? startIndex : tokens.size() - 1;
            for (int i = begin; i >= 0; --i) {
                if (tokens.at(i).symbol == symbol) ++depth;
                else if (tokens.at(i).symbol == target && --depth == 0) return tokens.at(i).position;
            }
            block = block.previous();
        }
        ++scannedBlocks;
        scannedChars += block.isValid() ? block.length() : 0;
    }
    return -1;
}
}

QPair<int, int> SqlEditor::matchingBracketPair(int position) const {
    const auto isBracket = [](QChar c) {
        switch (c.unicode()) {
        case '(': case ')': case '[': case ']': case '{': case '}':
            return true;
        default:
            return false;
        }
    };
    const int bracket = isBracket(document()->characterAt(position)) ? position
        : position > 0 && isBracket(document()->characterAt(position - 1)) ? position - 1 : -1;
    if (bracket < 0) return {-1, -1};
    const int revision = document()->revision();
    if (bracketRevision_ != revision || lastBracketPosition_ != bracket) {
        bracketRevision_ = revision;
        lastBracketPosition_ = bracket;
        lastBracketMatch_ = findMatchingBracketLocal(document(), bracket);
    }
    if (lastBracketMatch_ < 0) return {-1, -1};
    return {bracket, lastBracketMatch_};
}

QList<QTextEdit::ExtraSelection> SqlEditor::bracketSelections() const {
    const QPair<int, int> pair = matchingBracketPair(textCursor().position());
    if (pair.first < 0 || pair.second < 0) return {};
    QList<QTextEdit::ExtraSelection> selections;
    for (int index : {pair.first, pair.second}) {
        QTextEdit::ExtraSelection selection;
        selection.cursor = QTextCursor(document());
        selection.cursor.setPosition(index);
        selection.cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
        selection.format.setBackground(
            Theme::semanticColor(Theme::SemanticColor::AccentSurface, palette()));
        selection.format.setForeground(palette().text().color());
        selections.append(selection);
    }
    return selections;
}

void SqlEditor::updateExtraSelections(bool force) {
    if (native_) return;
    const QTextCursor cursor = textCursor();
    // Skip full-width line highlight and bracket matching while dragging or holding
    // a selection so setExtraSelections() does not force full-viewport repaints and
    // break QPlainTextEdit's incremental scroll blit optimization.
    const bool suppressLineAndBracket = mouseDragging_ || cursor.hasSelection();
    const int activeBlock = suppressLineAndBracket ? -1 : cursor.blockNumber();
    const QPair<int, int> bracketPair = suppressLineAndBracket
        ? QPair<int, int>{-1, -1} : matchingBracketPair(cursor.position());

    if (!force && extraSelectionsInitialized_
            && lastExtraBlock_ == activeBlock
            && lastExtraBracket_ == bracketPair.first
            && lastExtraBracketMatch_ == bracketPair.second
            && lastExtraExecutionStart_ == executionStart_
            && lastExtraExecutionLength_ == executionLength_
            && lastExtraDiagnosticStart_ == diagnosticStart_
            && lastExtraDiagnosticLength_ == diagnosticLength_) {
        return;
    }

    extraSelectionsInitialized_ = true;
    lastExtraBlock_ = activeBlock;
    lastExtraBracket_ = bracketPair.first;
    lastExtraBracketMatch_ = bracketPair.second;
    lastExtraExecutionStart_ = executionStart_;
    lastExtraExecutionLength_ = executionLength_;
    lastExtraDiagnosticStart_ = diagnosticStart_;
    lastExtraDiagnosticLength_ = diagnosticLength_;

    QList<QTextEdit::ExtraSelection> selections;
    if (activeBlock >= 0) {
        QTextEdit::ExtraSelection selection;
        selection.format.setBackground(palette().alternateBase());
        selection.format.setProperty(QTextFormat::FullWidthSelection, true);
        selection.cursor = cursor;
        selection.cursor.clearSelection();
        selections.append(selection);
    }

    if (executionStart_ >= 0 && executionLength_ > 0) {
        QTextEdit::ExtraSelection execution;
        execution.cursor = QTextCursor(document());
        execution.cursor.setPosition(qMin(executionStart_, document()->characterCount() - 1));
        execution.cursor.setPosition(qMin(executionStart_ + executionLength_,
            document()->characterCount() - 1), QTextCursor::KeepAnchor);
        QColor color = Theme::semanticColor(Theme::SemanticColor::Accent, palette());
        color.setAlpha(28);
        execution.format.setBackground(color);
        selections.append(execution);
    }
    if (bracketPair.first >= 0 && bracketPair.second >= 0) {
        const QColor surface = Theme::semanticColor(Theme::SemanticColor::AccentSurface, palette());
        const QColor textColor = palette().text().color();
        for (int index : {bracketPair.first, bracketPair.second}) {
            QTextEdit::ExtraSelection matchSelection;
            matchSelection.cursor = QTextCursor(document());
            matchSelection.cursor.setPosition(index);
            matchSelection.cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
            matchSelection.format.setBackground(surface);
            matchSelection.format.setForeground(textColor);
            selections.append(matchSelection);
        }
    }
    if (diagnosticStart_ >= 0) {
        QTextEdit::ExtraSelection diagnostic;
        diagnostic.cursor = QTextCursor(document());
        diagnostic.cursor.setPosition(diagnosticStart_);
        diagnostic.cursor.setPosition(qMin(diagnosticStart_ + diagnosticLength_,
            document()->characterCount() - 1), QTextCursor::KeepAnchor);
        diagnostic.format.setUnderlineStyle(QTextCharFormat::WaveUnderline);
        diagnostic.format.setUnderlineColor(
            Theme::semanticColor(Theme::SemanticColor::Danger, palette()));
        diagnostic.format.setToolTip(diagnosticMessage_);
        selections.append(diagnostic);
    }
    setExtraSelections(selections);
}

void SqlEditor::paintLineNumberArea(QPaintEvent* event) {
    QPainter painter(lineNumberArea_);
    painter.fillRect(event->rect(), palette().alternateBase());
    painter.setPen(palette().mid().color());
    painter.drawLine(lineNumberArea_->width() - 1, event->rect().top(),
                     lineNumberArea_->width() - 1, event->rect().bottom());

    QTextBlock block = firstVisibleBlock();
    int blockNumber = block.blockNumber();
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    int bottom = top + qRound(blockBoundingRect(block).height());
    const int currentBlock = textCursor().blockNumber();
    const QColor currentColor = Theme::semanticColor(Theme::SemanticColor::Accent, palette());
    const QColor numberColor = Theme::semanticColor(Theme::SemanticColor::MutedText, palette());
    const int lineHeight = fontMetrics().height();
    const bool markers = !breakpointLines_.isEmpty() || debugLine_ > 0;

    while (block.isValid() && top <= event->rect().bottom()) {
        if (block.isVisible() && bottom >= event->rect().top()) {
            const int line = blockNumber + 1;
            if (breakpointLines_.contains(line)) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(
                    Theme::semanticColor(Theme::SemanticColor::Danger, palette()));
                const int diameter = qMin(10, lineHeight - 4);
                painter.drawEllipse(3, top + (lineHeight - diameter) / 2,
                    diameter, diameter);
            }
            if (debugLine_ == line) {
                QPolygon marker;
                const int middle = top + lineHeight / 2;
                marker << QPoint(15, middle - 5) << QPoint(24, middle)
                       << QPoint(15, middle + 5);
                painter.setPen(Qt::NoPen);
                painter.setBrush(
                    Theme::semanticColor(Theme::SemanticColor::Warning, palette()));
                painter.drawPolygon(marker);
            }
            painter.setPen(blockNumber == currentBlock ? currentColor : numberColor);
            painter.drawText(
                markers ? 24 : 0,
                top,
                lineNumberArea_->width() - (markers ? 30 : 6),
                lineHeight,
                Qt::AlignRight,
                QString::number(blockNumber + 1));
        }
        block = block.next();
        top = bottom;
        bottom = top + qRound(blockBoundingRect(block).height());
        ++blockNumber;
    }
}
