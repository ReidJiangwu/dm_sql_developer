#pragma once

#include <QByteArray>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QtGlobal>
#include <memory>

class SqlEditor;

class ScintillaEditorHost final {
public:
    explicit ScintillaEditorHost(SqlEditor& editor);
    ~ScintillaEditorHost();

    [[nodiscard]] bool isValid() const;
    qintptr send(unsigned message, quintptr wParam = 0, qintptr lParam = 0) const;
    [[nodiscard]] int byteAt(int offset) const;
    [[nodiscard]] int offsetAt(int byte) const;
    [[nodiscard]] QByteArray bytes(int start, int end) const;
    [[nodiscard]] QRect cursorRect() const;
    void setVisible(bool visible);
    void focus();
    [[nodiscard]] bool hasFocus() const;
    [[nodiscard]] bool isSelectingWithMouse() const;

private:
    struct Windows;
    std::unique_ptr<Windows> windows_;
};
