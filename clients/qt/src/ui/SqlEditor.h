#pragma once

#include <QByteArray>
#include <QHash>
#include <QColor>
#include <QPlainTextEdit>
#include <QSet>
#include <QStringList>
#include <QTextEdit>
#include <memory>

class ScintillaEditorHost;

class LineNumberArea;
class SqlSyntaxHighlighter;
class QEvent;
class QFocusEvent;
class QCompleter;
class QContextMenuEvent;
class QKeyEvent;
class QMouseEvent;
class QMenu;
class QStandardItemModel;

struct SqlCompletionItem {
    QString name;
    QString insertText;
    QString owner;
    QString detail;
};
class QPaintEvent;
class QResizeEvent;
class QTimer;
class QWidget;

struct SqlSyntaxStyle {
    bool enabled = true;
    bool bold = false;
    bool italic = false;
    QColor lightColor;
    QColor darkColor;
};

struct SqlSyntaxHighlightingSettings {
    bool enabled = true;
    SqlSyntaxStyle keywords;
    SqlSyntaxStyle comments;
    SqlSyntaxStyle strings;
    SqlSyntaxStyle numbers;
    SqlSyntaxStyle symbols;
    SqlSyntaxStyle custom;
    QStringList customKeywords;
};

class SqlEditor final : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit SqlEditor(QWidget* parent = nullptr, bool nativeProgramEditor = false);
    ~SqlEditor() override;

    [[nodiscard]] bool usesNativeEditor() const { return native_ != nullptr; }
    [[nodiscard]] QString toPlainText() const;
    [[nodiscard]] QByteArray textUtf8() const;
    void setPlainText(const QString& text);
    void prepareHiddenSource();
    void appendPlainText(const QString& text);
    void insertPlainText(const QString& text);
    void setReadOnly(bool readOnly);
    void setPlaceholderText(const QString& text);
    void setLineWrapMode(LineWrapMode mode);
    [[nodiscard]] int blockCount() const;
    [[nodiscard]] QRect cursorRect() const;
    using QPlainTextEdit::cursorRect;
    [[nodiscard]] bool hasEditorFocus() const;
    [[nodiscard]] bool isSelectingWithMouse() const;
    [[nodiscard]] bool canUndoText() const;
    [[nodiscard]] bool canRedoText() const;
    void undo();
    void redo();
    [[nodiscard]] int selectionAnchor() const;
    [[nodiscard]] QPair<int, int> selectionRange() const;
    [[nodiscard]] QPair<int, int> lineColumnAt(int offset) const;
    [[nodiscard]] QPair<int, int> cursorLineColumn() const;
    [[nodiscard]] QString lineText(int line) const;
    [[nodiscard]] int clampedLineOffset(int line, int column) const;
    [[nodiscard]] int textRevision() const;
    [[nodiscard]] QPoint scrollPosition() const;
    void restoreScrollPosition(const QPoint& position);
    void ensureCursorVisible();
    void centerCursor();

    // Public document coordinates are UTF-16 offsets, as used by the language server.
    [[nodiscard]] int textLength() const;
    [[nodiscard]] QString textRange(int start, int end) const;
    [[nodiscard]] int cursorOffset() const;
    [[nodiscard]] int offsetAtLineColumn(int line, int column) const;
    [[nodiscard]] bool isTextModified() const;
    void setTextModified(bool modified);
    void selectTextRange(int start, int end, bool reveal = false);
    void replaceTextRange(int start, int end, const QString& text);

    [[nodiscard]] bool hasUsableEditingArea() const;
    void setCompletionWords(QStringList words);
    void showCompletions();
    void applyLanguageCompletions(
        const QStringList& labels, const QStringList& displayTexts);
    void applyCompletionItems(const QList<SqlCompletionItem>& items);
    void showCompletionStatus(const QString& message);
    [[nodiscard]] static int completionPrefixStart(const QString& text, int position);
    [[nodiscard]] static QString completionInsertionText(const QString& text, int position,
        const QString& insertion);
    void setExecutionRange(int start, int length);
    void showDiagnostic(int position, int length, const QString& message);
    void clearDiagnostic();
    void setBreakpointLines(const QSet<int>& lines);
    void setDebugLine(int line);
    [[nodiscard]] bool goToLine(int line);
    void revealCursorNearTop(int position = -1);
    void goToDefinition(int position = -1, bool openObjectIfMissing = false);
    void setObjectNavigationEnabled(bool enabled);
    void reloadSyntaxHighlighting();
    [[nodiscard]] bool canCommentSelection() const;
    [[nodiscard]] bool canUncommentSelection() const;
    void commentSelection();
    void uncommentSelection();
    void populateSnippetMenu(QMenu* menu, int position = -1);
    void insertSnippet(const QString& sql, const QString& placeholder = {});
    [[nodiscard]] static SqlSyntaxHighlightingSettings defaultSyntaxHighlightingSettings();
    [[nodiscard]] static SqlSyntaxHighlightingSettings syntaxHighlightingSettings();
    static void saveSyntaxHighlightingSettings(
        const SqlSyntaxHighlightingSettings& settings);
    [[nodiscard]] static QStringList objectReferenceAt(
        const QString& text, int position);
    [[nodiscard]] QStringList objectReferenceAtPosition(
        int position = -1, bool preferSelection = false,
        bool allowTrailingEdge = true) const;

signals:
    void textEdited(int position, int removed, int added, const QString& inserted);
    void textModificationChanged(bool modified);
    void lineNumberClicked(int line);
    void objectNavigationRequested(QStringList parts);
    void contextMenuAboutToShow(QMenu* menu, int position);

protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;

private:
    friend class ScintillaEditorHost;
    void showEditorContextMenu(int position, const QPoint& global);
    void handleCompletionInput(const QString& input, int key);
    void handleScintillaNotification(unsigned code, int modifications, qintptr position,
        qintptr length, const char* text, int margin, int updated);
    void applyScintillaAppearance();
    void styleScintillaThrough(int byte, int lineBudget = -1) const;
    void queueScintillaStyling(int through);
    void processScintillaStyling();
    void updateScintillaBraceMatch();
    int pendingStylePosition_ = 0;
    QTimer* nativeStyleTimer_ = nullptr;
    QTimer* nativeBraceTimer_ = nullptr;
    void updateScintillaMarkers();
    void updateScintillaHighlights();
    std::unique_ptr<ScintillaEditorHost> native_;
    bool nativeReset_ = false;
    bool nativeForcedModified_ = false;
    bool nativeUndoAvailable_ = false;
    bool nativeRedoAvailable_ = false;
    int nativeRevision_ = 0;
    int nativeLastCursor_ = 0;
    int nativeLastAnchor_ = 0;

    [[nodiscard]] QPair<int, int> selectedBlockComment() const;
    // A drag extends or shrinks a selection from a fixed anchor.
    mutable int commentAnchor_ = -1;
    mutable int commentCheckedEnd_ = -1;
    mutable int nearestCommentMarker_ = -1;
    mutable int blockCommentRevision_ = -1;
    mutable int blockCommentStart_ = -1;
    mutable int blockCommentEnd_ = -1;
    mutable QPair<int, int> blockCommentResult_{-1, -1};
    friend class LineNumberArea;

    [[nodiscard]] bool hasTextAt(const QPoint& point) const;

    [[nodiscard]] int lineNumberAreaWidth() const;
    void updateLineNumberAreaWidth();
    void updateLineNumberArea(const QRect& rect, int dy);
    void updateLineNumberForBlock(int blockNumber);
    void updateSelectionStyle();
    void highlightCurrentLine();
    void updateExtraSelections(bool force = false);
    [[nodiscard]] QPair<int, int> matchingBracketPair(int position) const;
    mutable int bracketRevision_ = -1;
    mutable int lastBracketPosition_ = -1;
    mutable int lastBracketMatch_ = -1;
    [[nodiscard]] QList<QTextEdit::ExtraSelection> bracketSelections() const;
    void paintLineNumberArea(QPaintEvent* event);
    void handleLineNumberClick(int y, const QPoint* menuPosition = nullptr);
    void showCompletionList(const QStringList& words,
        const QHash<QString, QString>& insertTexts = {});

    QWidget* lineNumberArea_ = nullptr;
    SqlSyntaxHighlighter* syntaxHighlighter_ = nullptr;
    QCompleter* completer_ = nullptr;
    QStandardItemModel* completionModel_ = nullptr;
    QStringList completionWords_;
    QTimer* completionTimer_ = nullptr;
    int executionStart_ = -1;
    int executionLength_ = 0;
    int diagnosticStart_ = -1;
    int diagnosticLength_ = 0;
    QString diagnosticMessage_;
    QSet<int> breakpointLines_;
    int debugLine_ = 0;
    bool objectNavigationEnabled_ = false;
    bool mouseDragging_ = false;
    int cachedLineNumberWidth_ = -1;
    int lastCursorBlock_ = -1;
    bool extraSelectionsInitialized_ = false;
    int lastExtraBlock_ = -1;
    int lastExtraBracket_ = -1;
    int lastExtraBracketMatch_ = -1;
    int lastExtraExecutionStart_ = -1;
    int lastExtraExecutionLength_ = 0;
    int lastExtraDiagnosticStart_ = -1;
    int lastExtraDiagnosticLength_ = 0;
};
