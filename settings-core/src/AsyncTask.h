#pragma once

#include <QHash>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QThreadPool>

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace LerpAsync {

// Tracks monotonic per-slot generation tokens so superseded or post-destruction
// background results are dropped automatically before touching GUI-thread state.
class Runner
{
public:
    explicit Runner(QObject *owner)
        : m_state(std::make_shared<State>(owner))
    {
        if (owner) {
            auto state = m_state;
            m_destroyedConn = QObject::connect(owner, &QObject::destroyed, [state]() {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->owner = nullptr;
            });
        }
    }

    ~Runner()
    {
        QObject::disconnect(m_destroyedConn);
        cancelAll();
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->owner = nullptr;
    }

    Runner(const Runner &) = delete;
    Runner &operator=(const Runner &) = delete;

    void cancel(const QString &slot)
    {
        if (auto it = m_gens.find(slot); it != m_gens.end())
            it.value()->fetch_add(1, std::memory_order_acq_rel);
    }

    void cancelAll()
    {
        for (auto it = m_gens.cbegin(); it != m_gens.cend(); ++it)
            it.value()->fetch_add(1, std::memory_order_acq_rel);
    }

    template <typename WorkFn, typename DoneFn>
    void run(const QString &slot, WorkFn &&work, DoneFn &&onDone)
    {
        auto &counter = m_gens[slot];
        if (!counter)
            counter = std::make_shared<std::atomic<quint64>>(0);
        const quint64 token = counter->fetch_add(1, std::memory_order_acq_rel) + 1;

        auto state = m_state;
        auto sharedCounter = counter;
        QThreadPool::globalInstance()->start(
            [state, sharedCounter, token,
             workFn = std::forward<WorkFn>(work),
             doneFn = std::forward<DoneFn>(onDone)]() mutable {
                if (sharedCounter->load(std::memory_order_acquire) != token)
                    return;
                auto result = workFn();
                if (sharedCounter->load(std::memory_order_acquire) != token)
                    return;

                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->owner || sharedCounter->load(std::memory_order_acquire) != token)
                    return;
                QMetaObject::invokeMethod(
                    state->owner,
                    [sharedCounter, token,
                     res = std::move(result),
                     done = std::move(doneFn)]() mutable {
                        if (sharedCounter->load(std::memory_order_acquire) != token)
                            return;
                        done(std::move(res));
                    },
                    Qt::QueuedConnection);
            });
    }

private:
    struct State
    {
        explicit State(QObject *o)
            : owner(o)
        {
        }

        std::mutex mutex;
        QObject *owner = nullptr;
    };

    std::shared_ptr<State> m_state;
    QMetaObject::Connection m_destroyedConn;
    QHash<QString, std::shared_ptr<std::atomic<quint64>>> m_gens;
};

} // namespace LerpAsync
