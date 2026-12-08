#include "CapsLock.h"

#ifdef LERP_HAVE_WAYLAND_CLIENT
#include <QGuiApplication>
#include <algorithm>
#include <cstring>
#include <unistd.h>
#include <wayland-client.h>
#endif

#ifdef LERP_HAVE_WAYLAND_CLIENT
namespace {

void handleKeymap(void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t)
{
    ::close(fd);
}

void handleEnter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
void handleLeave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
void handleKey(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {}
void handleRepeatInfo(void *, wl_keyboard *, int32_t, int32_t) {}
void handleSeatName(void *, wl_seat *, const char *) {}

} // namespace
#endif

CapsLock::CapsLock(QObject *parent)
    : QObject(parent)
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    if (!qGuiApp)
        return;
    auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!wayland || !wayland->display())
        return;

    // Bind our own wl_seat via wl_registry because Qt already owns the listener on wayland->seat().
    m_registry = wl_display_get_registry(wayland->display());
    if (!m_registry)
        return;

    static const wl_registry_listener registryListener = {
        [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
            static_cast<CapsLock *>(data)->handleRegistryGlobal(registry, name, interface, version);
        },
        [](void *data, wl_registry *, uint32_t name) {
            static_cast<CapsLock *>(data)->handleRegistryGlobalRemove(name);
        },
    };
    wl_registry_add_listener(m_registry, &registryListener, this);
    wl_display_flush(wayland->display());
    connect(qGuiApp, &QCoreApplication::aboutToQuit, this, &CapsLock::releaseAll);
#endif
}

CapsLock::~CapsLock()
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    auto *wayland = qGuiApp ? qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>() : nullptr;
    if (!wayland || !wayland->display()) {
        m_keyboard = nullptr;
        m_seat = nullptr;
        m_registry = nullptr;
        return;
    }
    releaseAll();
#endif
}

void CapsLock::handleRegistryGlobal(wl_registry *registry, quint32 name,
                                    const char *interface, quint32 version)
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    if (m_seat || std::strcmp(interface, wl_seat_interface.name) != 0)
        return;

    const uint32_t bindVersion = std::min<uint32_t>(version, 5u);
    m_seat = static_cast<wl_seat *>(
        wl_registry_bind(registry, name, &wl_seat_interface, bindVersion));
    if (!m_seat)
        return;

    m_seatName = name;
    static const wl_seat_listener seatListener = {
        [](void *data, wl_seat *, uint32_t capabilities) {
            static_cast<CapsLock *>(data)->handleSeatCapabilities(capabilities);
        },
        handleSeatName,
    };
    wl_seat_add_listener(m_seat, &seatListener, this);
#else
    Q_UNUSED(registry);
    Q_UNUSED(name);
    Q_UNUSED(interface);
    Q_UNUSED(version);
#endif
}

void CapsLock::handleRegistryGlobalRemove(quint32 name)
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    if (!m_seat || name != m_seatName)
        return;
    releaseKeyboard();
    releaseSeat();
    setAvailable(false);
    setActive(false);
#else
    Q_UNUSED(name);
#endif
}

void CapsLock::handleSeatCapabilities(quint32 capabilities)
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    const bool hasKeyboard = (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (hasKeyboard && !m_keyboard && m_seat) {
        static const wl_keyboard_listener keyboardListener = {
            handleKeymap,
            handleEnter,
            handleLeave,
            handleKey,
            [](void *data, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t locked, uint32_t) {
                static_cast<CapsLock *>(data)->setActive(isCapsLocked(locked));
            },
            handleRepeatInfo,
        };
        m_keyboard = wl_seat_get_keyboard(m_seat);
        if (m_keyboard) {
            wl_keyboard_add_listener(m_keyboard, &keyboardListener, this);
            setAvailable(true);
        }
    } else if (!hasKeyboard && m_keyboard) {
        releaseKeyboard();
        setAvailable(false);
        setActive(false);
    }
#else
    Q_UNUSED(capabilities);
#endif
}

void CapsLock::releaseKeyboard()
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    if (!m_keyboard)
        return;
    if (wl_keyboard_get_version(m_keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(m_keyboard);
    else
        wl_keyboard_destroy(m_keyboard);
    m_keyboard = nullptr;
#endif
}

void CapsLock::releaseSeat()
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    if (!m_seat)
        return;
    if (wl_seat_get_version(m_seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
        wl_seat_release(m_seat);
    else
        wl_seat_destroy(m_seat);
    m_seat = nullptr;
    m_seatName = 0;
#endif
}

void CapsLock::releaseAll()
{
#ifdef LERP_HAVE_WAYLAND_CLIENT
    releaseKeyboard();
    releaseSeat();
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
#endif
}

void CapsLock::setAvailable(bool available)
{
    if (m_available == available)
        return;
    m_available = available;
    emit availableChanged();
}

void CapsLock::setActive(bool active)
{
    if (m_active == active)
        return;
    m_active = active;
    emit activeChanged();
}
