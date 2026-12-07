#include "ScintillaEditorHost.h"
#include "SqlEditor.h"

#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QKeyEvent>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>
#include <Scintilla.h>

extern "C" int Scintilla_RegisterClasses(void* instance);

struct ScintillaEditorHost::Windows {
    SqlEditor& editor;
    HWND parent = nullptr;
    HWND control = nullptr;
    SciFnDirect directFunction = nullptr;
    sptr_t directPointer = 0;
    DWORD controlThread = 0;
    DWORD gutterClickTime = 0;
    int gutterClickLine = -1;
    POINT gutterClickPoint{};
    LPARAM suppressedCharacter = 0;

    void resizeToViewport() const {
        RECT area{};
        if (control && GetClientRect(parent, &area))
            SetWindowPos(control, nullptr, 0, 0, area.right, area.bottom,
                SWP_NOACTIVATE | SWP_NOZORDER);
    }

    static LRESULT CALLBACK parentProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
            UINT_PTR id, DWORD_PTR data) {
        auto& self = *reinterpret_cast<Windows*>(data);
        if (message == WM_NOTIFY) {
            const auto* header = reinterpret_cast<const NMHDR*>(lParam);
            if (header && header->hwndFrom == self.control) {
                const auto& note = *reinterpret_cast<const SCNotification*>(lParam);
                self.editor.handleScintillaNotification(note.nmhdr.code, note.modificationType,
                    note.position, note.length, note.text, note.margin, note.updated);
                return 0;
            }
        } else if (message == WM_SIZE) {
            self.resizeToViewport();
        } else if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, parentProc, id);
            self.parent = nullptr;
        }
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }

    static LRESULT CALLBACK controlProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
            UINT_PTR id, DWORD_PTR data) {
        auto& self = *reinterpret_cast<Windows*>(data);
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, controlProc, id);
            self.control = nullptr;
        } else if (message == WM_CONTEXTMENU) {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool keyboard = point.x == -1 && point.y == -1;
            if (!keyboard) ScreenToClient(hwnd, &point);
            const qreal scale = self.editor.devicePixelRatioF();
            const QPoint local(qRound(point.x / scale), qRound(point.y / scale));
            if (keyboard) {
                const QPoint cursor = self.editor.cursorRect().bottomLeft();
                self.editor.showEditorContextMenu(self.editor.cursorOffset(),
                    self.editor.viewport()->mapToGlobal(cursor));
            } else {
                const auto gutter = self.editor.native_->send(SCI_GETMARGINWIDTHN, 0)
                    + self.editor.native_->send(SCI_GETMARGINWIDTHN, 1);
                const int byte = self.editor.native_->send(
                    SCI_POSITIONFROMPOINT, qMax(static_cast<qintptr>(point.x), gutter + 1), point.y);
                self.editor.showEditorContextMenu(byte >= 0 ? self.editor.native_->offsetAt(byte)
                    : self.editor.cursorOffset(), self.editor.viewport()->mapToGlobal(local));
            }
            return 0;
        } else if ((message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK)
                && self.editor.property("doubleClickBreakpointGutter").toBool()) {
            auto* native = self.editor.native_.get();
            const int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
            const auto gutter = native->send(SCI_GETMARGINWIDTHN, 0) + native->send(SCI_GETMARGINWIDTHN, 1);
            if (x >= 0 && x < gutter && y >= 0) {
                const auto byte = native->send(SCI_POSITIONFROMPOINT, gutter + 1, y);
                if (byte < 0) return 0;
                const int line = native->send(SCI_LINEFROMPOSITION, byte);
                const auto rowY = native->send(SCI_POINTYFROMPOSITION, 0, byte);
                if (y >= rowY + native->send(SCI_TEXTHEIGHT, line)) return 0;
                const DWORD now = GetTickCount();
                if (self.gutterClickLine == line && now - self.gutterClickTime <= GetDoubleClickTime()
                        && qAbs(x - self.gutterClickPoint.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2
                        && qAbs(y - self.gutterClickPoint.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2) {
                    self.gutterClickLine = -1;
                    emit self.editor.lineNumberClicked(line + 1);
                } else {
                    self.gutterClickLine = line;
                    self.gutterClickTime = now;
                    self.gutterClickPoint = {x, y};
                }
                return 0;
            }
            self.gutterClickLine = -1;
        }
        if (message == WM_LBUTTONDOWN && (wParam & MK_CONTROL)) {
            const int byte = self.editor.native_->send(SCI_POSITIONFROMPOINTCLOSE,
                GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (byte >= 0) {
                const int offset = self.editor.native_->offsetAt(byte);
                const auto parts = self.editor.objectReferenceAtPosition(offset, false, true);
                if (self.editor.objectNavigationEnabled_ && !parts.isEmpty()) {
                    self.editor.goToDefinition(offset, true);
                    return 0;
                }
            }
        } else if ((message == WM_CHAR || message == WM_SYSCHAR) && self.suppressedCharacter
                && (lParam & 0x01ff0000) == self.suppressedCharacter) {
            self.suppressedCharacter = 0;
            return 0;
        } else if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
            self.suppressedCharacter = 0;
            Qt::KeyboardModifiers modifiers;
            if (GetKeyState(VK_CONTROL) < 0) modifiers |= Qt::ControlModifier;
            if (GetKeyState(VK_SHIFT) < 0) modifiers |= Qt::ShiftModifier;
            if (GetKeyState(VK_MENU) < 0) modifiers |= Qt::AltModifier;
            int key = 0;
            if (wParam >= VK_F1 && wParam <= VK_F24) key = Qt::Key_F1 + wParam - VK_F1;
            else if (modifiers.testFlag(Qt::ControlModifier) && (wParam == 'G'
                    || wParam == 'F' || wParam == 'H' || wParam == VK_SPACE))
                key = wParam == VK_SPACE ? Qt::Key_Space : static_cast<int>(wParam);
            else if (wParam == VK_ESCAPE) key = Qt::Key_Escape;
            else if (wParam == VK_OEM_2) key = Qt::Key_Slash;
            else if (wParam == VK_OEM_5) key = Qt::Key_Backslash;
            if (key != 0) {
                QKeyEvent event(QEvent::KeyPress, key, modifiers);
                event.ignore();
                QCoreApplication::sendEvent(&self.editor, &event);
                if (event.isAccepted()) {
                    self.suppressedCharacter = lParam & 0x01ff0000;
                    return 0;
                }
            }
            if (wParam == VK_BACK || wParam == VK_DELETE) {
                const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
                if (!self.editor.isReadOnly())
                    self.editor.handleCompletionInput({}, wParam == VK_BACK ? Qt::Key_Backspace : Qt::Key_Delete);
                return result;
            }
        } else if (message == WM_CHAR && (wParam == '.' || wParam == '(' || wParam == ','
                || wParam == '_' || QChar(static_cast<ushort>(wParam)).isLetterOrNumber())) {
            const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
            if (!self.editor.isReadOnly())
                self.editor.handleCompletionInput(QString(QChar(static_cast<ushort>(wParam))), 0);
            return result;
        }
        return DefSubclassProc(hwnd, message, wParam, lParam);
    }
};

ScintillaEditorHost::ScintillaEditorHost(SqlEditor& editor)
    : windows_(new Windows{editor}) {
    if (QGuiApplication::platformName() != QStringLiteral("windows")) return;
    static const HINSTANCE module = GetModuleHandleW(nullptr);
    static const bool registered = Scintilla_RegisterClasses(module) != 0;
    if (!registered) return;
    windows_->parent = reinterpret_cast<HWND>(editor.viewport()->winId());
    windows_->control = CreateWindowExW(0, L"Scintilla", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN,
        0, 0, 0, 0, windows_->parent, nullptr, module, nullptr);
    if (!windows_->control) return;
    const auto data = reinterpret_cast<DWORD_PTR>(windows_.get());
    if (!SetWindowSubclass(windows_->parent, Windows::parentProc, 1, data)
            || !SetWindowSubclass(windows_->control, Windows::controlProc, 1, data)) {
        RemoveWindowSubclass(windows_->parent, Windows::parentProc, 1);
        DestroyWindow(windows_->control);
        windows_->control = nullptr;
        return;
    }
    windows_->directFunction = reinterpret_cast<SciFnDirect>(
        SendMessageW(windows_->control, SCI_GETDIRECTFUNCTION, 0, 0));
    windows_->directPointer = SendMessageW(windows_->control, SCI_GETDIRECTPOINTER, 0, 0);
    windows_->controlThread = GetCurrentThreadId();
    send(SCI_SETCODEPAGE, SC_CP_UTF8);
    send(SCI_SETEOLMODE, SC_EOL_LF);
    send(SCI_SETPASTECONVERTENDINGS, 1);
    send(SCI_ALLOCATELINECHARACTERINDEX, SC_LINECHARACTERINDEX_UTF16);
    send(SCI_SETMODEVENTMASK, SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT);
    send(SCI_SETCARETLINEVISIBLE, 1);
    send(SCI_SETSCROLLWIDTHTRACKING, 1);
    send(SCI_SETSCROLLWIDTH, 1);
    send(SCI_SETTECHNOLOGY, SC_TECHNOLOGY_DIRECTWRITE);
    windows_->resizeToViewport();
}

ScintillaEditorHost::~ScintillaEditorHost() {
    if (windows_->parent) RemoveWindowSubclass(windows_->parent, Windows::parentProc, 1);
    if (windows_->control) DestroyWindow(windows_->control);
}

bool ScintillaEditorHost::isValid() const { return windows_->control != nullptr; }

qintptr ScintillaEditorHost::send(unsigned message, quintptr wParam, qintptr lParam) const {
    if (windows_->control && windows_->directFunction && windows_->directPointer
            && GetCurrentThreadId() == windows_->controlThread) {
        return windows_->directFunction(windows_->directPointer, message, wParam, lParam);
    }
    return SendMessageW(windows_->control, message, wParam, lParam);
}

int ScintillaEditorHost::byteAt(int offset) const {
    const auto line = send(SCI_LINEFROMINDEXPOSITION, offset, SC_LINECHARACTERINDEX_UTF16);
    const auto base = send(SCI_INDEXPOSITIONFROMLINE, line, SC_LINECHARACTERINDEX_UTF16);
    const auto start = send(SCI_POSITIONFROMLINE, line);
    const auto column = offset - base;
    const auto byte = send(SCI_POSITIONRELATIVECODEUNITS, start, column);
    // Scintilla returns zero when the offset splits a UTF-16 surrogate pair.
    // Resolve to the start of that character to keep edits on the current line.
    if (byte == 0 && column > 0)
        return static_cast<int>(send(SCI_POSITIONRELATIVECODEUNITS, start, column - 1));
    return static_cast<int>(byte);
}

int ScintillaEditorHost::offsetAt(int byte) const {
    const auto line = send(SCI_LINEFROMPOSITION, byte);
    const auto start = send(SCI_POSITIONFROMLINE, line);
    return static_cast<int>(send(SCI_INDEXPOSITIONFROMLINE, line, SC_LINECHARACTERINDEX_UTF16)
        + send(SCI_COUNTCODEUNITS, start, byte));
}

QByteArray ScintillaEditorHost::bytes(int start, int end) const {
    if (end <= start) return {};
    QByteArray buffer(end - start + 1, Qt::Uninitialized);
    Sci_TextRangeFull range{{start, end}, buffer.data()};
    send(SCI_GETTEXTRANGEFULL, 0, reinterpret_cast<qintptr>(&range));
    buffer.chop(1);
    return buffer;
}

QRect ScintillaEditorHost::cursorRect() const {
    const auto byte = send(SCI_GETCURRENTPOS);
    const auto height = send(SCI_TEXTHEIGHT, send(SCI_LINEFROMPOSITION, byte));
    const qreal scale = windows_->editor.devicePixelRatioF();
    return QRect(qRound(send(SCI_POINTXFROMPOSITION, 0, byte) / scale),
        qRound(send(SCI_POINTYFROMPOSITION, 0, byte) / scale), 1, qMax(1, qRound(height / scale)));
}

void ScintillaEditorHost::setVisible(bool visible) {
    ShowWindow(windows_->control, visible ? SW_SHOWNA : SW_HIDE);
}

void ScintillaEditorHost::focus() {
    if (IsWindowVisible(windows_->control) && !hasFocus()) SetFocus(windows_->control);
}
bool ScintillaEditorHost::hasFocus() const { return GetFocus() == windows_->control; }

bool ScintillaEditorHost::isSelectingWithMouse() const {
    return GetCapture() == windows_->control && GetKeyState(VK_LBUTTON) < 0;
}
