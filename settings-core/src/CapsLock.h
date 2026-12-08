#pragma once

#include <QObject>
#include <QtQml/qqmlregistration.h>

struct wl_keyboard;
struct wl_registry;
struct wl_seat;

// LerpSystem.CapsLock: tracks the Wayland keyboard Caps Lock modifier without polling.
class CapsLock : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool available READ isAvailable NOTIFY availableChanged)
    Q_PROPERTY(bool active READ isActive NOTIFY activeChanged)

public:
    explicit CapsLock(QObject *parent = nullptr);
    ~CapsLock() override;

    bool isAvailable() const { return m_available; }
    bool isActive() const { return m_active; }

    // xkb's real modifiers have fixed indices; Lock (Caps Lock) is bit 1.
    static constexpr bool isCapsLocked(quint32 lockedModifiers) noexcept
    {
        return (lockedModifiers & (1u << 1)) != 0;
    }

signals:
    void availableChanged();
    void activeChanged();

private:
    void setAvailable(bool available);
    void setActive(bool active);
    void handleRegistryGlobal(wl_registry *registry, quint32 name,
                              const char *interface, quint32 version);
    void handleRegistryGlobalRemove(quint32 name);
    void handleSeatCapabilities(quint32 capabilities);
    void releaseKeyboard();
    void releaseSeat();
    void releaseAll();

    wl_registry *m_registry = nullptr;
    wl_seat *m_seat = nullptr;
    quint32 m_seatName = 0;
    wl_keyboard *m_keyboard = nullptr;
    bool m_available = false;
    bool m_active = false;
};
