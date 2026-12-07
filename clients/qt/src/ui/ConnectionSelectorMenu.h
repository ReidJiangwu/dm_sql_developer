#pragma once

#include "../core/ConnectionStore.h"
#include "InterfaceIcons.h"

#include <QFont>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QMenu>
#include <QPointer>
#include <QTreeWidget>
#include <QWidgetAction>
#include <functional>

namespace ConnectionSelectorMenu {
constexpr int kProfileIndexRole = Qt::UserRole + 1;
constexpr int kGroupNameRole = Qt::UserRole + 2;

class SelectorTree final : public QTreeWidget {
public:
    explicit SelectorTree(QMenu* menu) : QTreeWidget(menu), menu_(menu) {
        setObjectName(QStringLiteral("connectionSelectorTree"));
        setHeaderHidden(true);
        setRootIsDecorated(true);
        setIndentation(16);
        setUniformRowHeights(true);
        setFrameShape(QFrame::NoFrame);
        setSelectionMode(QAbstractItemView::SingleSelection);
        setExpandsOnDoubleClick(false);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setIconSize(QSize(16, 16));
        setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        connect(this, &QTreeWidget::itemClicked, this,
            [this](QTreeWidgetItem* item, int) { activateItem(item); });
    }

    void setContext(QVector<ConnectionProfile> profiles,
            std::function<void(const ConnectionProfile&)> onSelect) {
        profiles_ = std::move(profiles);
        onSelect_ = std::move(onSelect);
    }

    void activateItem(QTreeWidgetItem* item) {
        if (!item || !(item->flags() & Qt::ItemIsEnabled)) return;
        const QVariant indexValue = item->data(0, kProfileIndexRole);
        if (!indexValue.isValid()) {
            item->setExpanded(!item->isExpanded());
            return;
        }
        const int index = indexValue.toInt();
        if (index < 0 || index >= profiles_.size()) return;
        const ConnectionProfile selected = profiles_.at(index);
        if (menu_) menu_->close();
        if (onSelect_) onSelect_(selected);
    }

protected:
    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape) {
            if (menu_) menu_->close();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            activateItem(currentItem());
            event->accept();
            return;
        }
        QTreeWidget::keyPressEvent(event);
    }

private:
    QPointer<QMenu> menu_;
    QVector<ConnectionProfile> profiles_;
    std::function<void(const ConnectionProfile&)> onSelect_;
};

inline SelectorTree* ensureTree(QMenu* menu) {
    menu->setObjectName(QStringLiteral("connectionSelectorMenu"));
    if (auto* existing = menu->findChild<QTreeWidget*>(QStringLiteral("connectionSelectorTree"))) {
        return static_cast<SelectorTree*>(existing);
    }
    menu->clear();
    auto* tree = new SelectorTree(menu);
    auto* action = new QWidgetAction(menu);
    action->setDefaultWidget(tree);
    menu->addAction(action);
    return tree;
}

inline QString profileTooltip(const ConnectionProfile& profile) {
    return QStringLiteral("%1@%2｜%3")
        .arg(profile.user, profile.effectiveEndpoints().isEmpty()
            ? QStringLiteral("无可用端点")
            : profile.effectiveEndpoints().constFirst().key(),
            profile.hasStoredCredential
                ? QStringLiteral("密码已安全保存")
                : QStringLiteral("需输入密码"));
}

inline void fitTreeSize(SelectorTree* tree, int visibleRows, int maxTextWidth) {
    const int rowHeight = qMax(28, tree->fontMetrics().height() + 10);
    const int width = qBound(260, maxTextWidth + 76, 420);
    const int height = qBound(48, visibleRows * rowHeight + 12, 420);
    tree->setFixedSize(width, height);
}

inline void populate(QMenu* menu, const QVector<ConnectionProfile>& profiles,
        const QString& currentId, std::function<void(const ConnectionProfile&)> onSelect) {
    if (!menu) return;
    SelectorTree* tree = ensureTree(menu);
    tree->clear();
    tree->setContext(profiles, std::move(onSelect));

    const QStringList groups = ConnectionStore::navigationGroups(profiles);
    const QFontMetrics metrics(tree->font());
    QTreeWidgetItem* currentItem = nullptr;
    int availableCount = 0;
    int visibleRows = 0;
    int maxTextWidth = 0;

    for (const QString& group : groups) {
        QVector<int> groupIndices;
        for (int i = 0; i < profiles.size(); ++i) {
            const ConnectionProfile& profile = profiles.at(i);
            if (profile.effectiveEndpoints().isEmpty()) continue;
            if ((group.isEmpty() && profile.group.trimmed().isEmpty())
                    || (!group.isEmpty()
                        && profile.group.compare(group, Qt::CaseInsensitive) == 0)) {
                groupIndices.append(i);
            }
        }
        if (groupIndices.isEmpty()) continue;
        const QString groupLabel = group.isEmpty() ? QStringLiteral("未分组") : group;
        const QString groupText = QStringLiteral("%1 (%2)").arg(groupLabel).arg(groupIndices.size());
        auto* groupItem = new QTreeWidgetItem(tree, {groupText});
        groupItem->setIcon(0, InterfaceIcons::icon(QStringLiteral(":/icons/folder.svg")));
        groupItem->setData(0, kGroupNameRole, group);
        QFont groupFont = groupItem->font(0);
        groupFont.setBold(true);
        groupItem->setFont(0, groupFont);
        groupItem->setExpanded(true);
        maxTextWidth = qMax(maxTextWidth, metrics.horizontalAdvance(groupText));
        ++visibleRows;

        for (int index : groupIndices) {
            const ConnectionProfile& profile = profiles.at(index);
            const bool isCurrent = !currentId.isEmpty() && profile.id == currentId;
            QString itemText = QStringLiteral("%1 [%2]")
                .arg(profile.name, connectionEnvironmentLabel(profile.environment));
            if (isCurrent) itemText += QStringLiteral("  ✓");
            auto* item = new QTreeWidgetItem(groupItem, {itemText});
            item->setIcon(0, InterfaceIcons::icon(profile.hasStoredCredential
                ? QStringLiteral(":/icons/database-link.svg")
                : QStringLiteral(":/icons/database.svg")));
            item->setData(0, Qt::UserRole, profile.id);
            item->setData(0, kProfileIndexRole, index);
            item->setToolTip(0, profileTooltip(profile));
            if (isCurrent) {
                QFont itemFont = item->font(0);
                itemFont.setBold(true);
                item->setFont(0, itemFont);
                currentItem = item;
            }
            maxTextWidth = qMax(maxTextWidth, metrics.horizontalAdvance(itemText) + 16);
            ++availableCount;
            ++visibleRows;
        }
    }

    if (availableCount == 0) {
        auto* empty = new QTreeWidgetItem(tree, {QStringLiteral("没有可用连接")});
        empty->setFlags(empty->flags() & ~Qt::ItemIsEnabled & ~Qt::ItemIsSelectable);
        visibleRows = 1;
        maxTextWidth = metrics.horizontalAdvance(empty->text(0));
    }

    fitTreeSize(tree, visibleRows, maxTextWidth);
    if (currentItem) {
        tree->setCurrentItem(currentItem);
        tree->scrollToItem(currentItem, QAbstractItemView::PositionAtCenter);
    }
    menu->adjustSize();
    tree->setFocus();
}
}
