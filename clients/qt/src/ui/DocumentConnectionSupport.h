#pragma once

#include "../core/ConnectionProfile.h"
#include "../security/CredentialStore.h"

#include <QMessageBox>
#include <QPointer>
#include <QVariant>
#include <utility>

// Preparing another connection must not overwrite a live document's identity,
// transaction state or results. The DPI candidate owns the eventual switch.
template<typename Document, typename StartConnection>
void connectDocumentWithCredentials(Document* document, const ConnectionProfile& profile,
        QByteArray sessionPassword, CredentialStore& store, bool requireSavedCredential,
        StartConnection startConnection) {
    if (document == nullptr) return;
    const QPointer<Document> guard(document);
    constexpr auto requestProperty = "connectionCredentialRequest";
    const qulonglong request = document->property(requestProperty).toULongLong() + 1;
    document->setProperty(requestProperty, QVariant::fromValue(request));
    const auto current = [&] {
        return guard && guard->property(requestProperty).toULongLong() == request;
    };
    const auto fail = [&](const QString& reason) {
        if (!current()) return;
        if (guard->isConnected()) {
            QMessageBox::warning(guard, QStringLiteral("无法切换连接"),
                QStringLiteral("目标连接：%1\n\n%2\n\n原窗口连接保留，未切换连接。")
                    .arg(profile.name, reason));
        } else {
            guard->setConnectionPending(profile, QStringLiteral("等待连接：%1").arg(reason));
        }
    };
    if (profile.id.isEmpty() || profile.name.isEmpty()) {
        sessionPassword.fill('\0');
        fail(QStringLiteral("未设置目标连接"));
        return;
    }
    if (!sessionPassword.isEmpty()) {
        if (!guard->isConnected())
            guard->setConnectionPending(profile, QStringLiteral("正在恢复当前会话凭据"));
        if (!current()) {
            sessionPassword.fill('\0');
            return;
        }
        startConnection(guard.data(), std::move(sessionPassword));
        return;
    }
    if (requireSavedCredential && !profile.hasStoredCredential) {
        fail(QStringLiteral("目标连接未保存密码"));
        return;
    }
    QString unavailableReason;
    if (!store.isAvailable(&unavailableReason)) {
        fail(unavailableReason);
        return;
    }
    if (!current()) return;
    if (!guard->isConnected())
        guard->setConnectionPending(profile, QStringLiteral("正在读取本机凭据"));
    if (!current()) return;
    CredentialResult result = store.read(profile.id);
    // A credential prompt can run a nested event loop. Ignore an older read if
    // the document was closed or another connection was selected meanwhile.
    if (!current()) {
        result.password.fill('\0');
        return;
    }
    if (!result.succeeded()) {
        result.password.fill('\0');
        fail(result.message);
        return;
    }
    startConnection(guard.data(), std::move(result.password));
}
