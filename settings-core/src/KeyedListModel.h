#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <utility>

// Reactive QAbstractListModel for QVariantMap lists with stable-key diffing so
// QML views update rows in place without rebuilding delegates or losing scroll/focus.
class KeyedListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Roles {
        EntryRole = Qt::UserRole + 1,
        KeyRole,
    };

    explicit KeyedListModel(QString keyField, QObject *parent = nullptr)
        : QAbstractListModel(parent)
        , m_keyField(std::move(keyField))
    {
    }

    int rowCount(const QModelIndex &parent = QModelIndex()) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_items.size());
    }

    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size())
            return {};
        const QVariantMap &item = m_items.at(index.row());
        if (role == EntryRole || role == Qt::DisplayRole)
            return item;
        if (role == KeyRole)
            return keyOf(item);
        return {};
    }

    QHash<int, QByteArray> roleNames() const override
    {
        return {
            {EntryRole, QByteArrayLiteral("modelData")},
            {KeyRole, QByteArrayLiteral("itemKey")},
        };
    }

    Q_INVOKABLE QVariantMap get(int index) const
    {
        if (index < 0 || index >= m_items.size())
            return {};
        return m_items.at(index);
    }

    QVariantList toVariantList() const
    {
        QVariantList out;
        out.reserve(m_items.size());
        for (const QVariantMap &item : m_items)
            out.append(item);
        return out;
    }

    void update(const QVariantList &incoming)
    {
        QList<QVariantMap> next;
        next.reserve(incoming.size());
        for (const QVariant &v : incoming) {
            if (v.canConvert<QVariantMap>())
                next.append(v.toMap());
        }

        const int prevCount = static_cast<int>(m_items.size());

        // Fast path: identical keys in identical order -> surgical dataChanged only.
        if (next.size() == m_items.size()) {
            bool sameOrder = true;
            for (qsizetype i = 0; i < next.size(); ++i) {
                if (keyOf(next.at(i)) != keyOf(m_items.at(i))) {
                    sameOrder = false;
                    break;
                }
            }
            if (sameOrder) {
                for (qsizetype i = 0; i < next.size(); ++i) {
                    if (m_items.at(i) != next.at(i)) {
                        m_items[i] = next.at(i);
                        const QModelIndex idx = index(static_cast<int>(i));
                        emit dataChanged(idx, idx, {EntryRole});
                    }
                }
                return;
            }
        }

        // Remove items whose keys disappeared.
        QHash<QString, int> nextKeyCounts;
        for (const QVariantMap &item : next)
            ++nextKeyCounts[keyOf(item)];

        for (int i = static_cast<int>(m_items.size()) - 1; i >= 0; --i) {
            const QString k = keyOf(m_items.at(i));
            auto it = nextKeyCounts.find(k);
            if (it == nextKeyCounts.end() || it.value() <= 0) {
                beginRemoveRows(QModelIndex(), i, i);
                m_items.removeAt(i);
                endRemoveRows();
            } else {
                --it.value();
            }
        }

        // Reconcile positions, updates, and inserts.
        for (int target = 0; target < static_cast<int>(next.size()); ++target) {
            const QVariantMap &wanted = next.at(target);
            const QString wantedKey = keyOf(wanted);

            int found = -1;
            for (int j = target; j < static_cast<int>(m_items.size()); ++j) {
                if (keyOf(m_items.at(j)) == wantedKey) {
                    found = j;
                    break;
                }
            }

            if (found == -1) {
                beginInsertRows(QModelIndex(), target, target);
                m_items.insert(target, wanted);
                endInsertRows();
            } else {
                if (found != target) {
                    // found > target always holds here (moving earlier), so destinationChild is target.
                    if (beginMoveRows(QModelIndex(), found, found, QModelIndex(), target)) {
                        m_items.move(found, target);
                        endMoveRows();
                    }
                }
                if (m_items.at(target) != wanted) {
                    m_items[target] = wanted;
                    const QModelIndex idx = index(target);
                    emit dataChanged(idx, idx, {EntryRole});
                }
            }
        }

        while (m_items.size() > next.size()) {
            const int last = static_cast<int>(m_items.size()) - 1;
            beginRemoveRows(QModelIndex(), last, last);
            m_items.removeAt(last);
            endRemoveRows();
        }

        if (static_cast<int>(m_items.size()) != prevCount)
            emit countChanged();
    }

signals:
    void countChanged();

private:
    QString keyOf(const QVariantMap &item) const
    {
        return item.value(m_keyField).toString();
    }

    QString m_keyField;
    QList<QVariantMap> m_items;
};
