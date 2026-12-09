#pragma once

#include <cstring>
#include <dlfcn.h>
#include <initializer_list>

namespace LerpDlopen {

inline void *openFirst(std::initializer_list<const char *> names)
{
    for (const char *name : names) {
        if (!name || name[0] == '\0')
            continue;
        if (void *handle = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL))
            return handle;
    }
    return nullptr;
}

template <typename Fn>
inline bool resolveSym(void *handle, const char *symbol, Fn &out)
{
    if (!handle || !symbol)
        return false;
    void *raw = ::dlsym(handle, symbol);
    if (!raw)
        return false;
    std::memcpy(&out, &raw, sizeof(out));
    return true;
}

} // namespace LerpDlopen
