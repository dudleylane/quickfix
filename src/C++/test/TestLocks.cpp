#include "TestLocks.h"

#include <dlfcn.h>
#include <pthread.h>
#include <utility>

namespace
{
thread_local const std::function<void()> *beforeUnlock = nullptr;

void callOnce(const std::function<void()> *&place)
{
    if (const std::function<void()> *const call = std::exchange(place, nullptr))
    {
        (*call)();
    }
}
} // namespace

void FIX::beforeNextUnlock(const std::function<void()> &call) { beforeUnlock = &call; }

// pthread_mutex_unlock() and pthread_rwlock_unlock() for the process, forwarding to libc's, or a sanitizer's: an
// executable's definition of a symbol the library references takes the library's calls.
extern "C" int pthread_mutex_unlock(pthread_mutex_t *mutex) noexcept
{
    using Unlock = int (*)(pthread_mutex_t *);
    static const Unlock nextUnlock = reinterpret_cast<Unlock>(::dlsym(RTLD_NEXT, "pthread_mutex_unlock"));
    callOnce(beforeUnlock);
    return nextUnlock(mutex);
}

extern "C" int pthread_rwlock_unlock(pthread_rwlock_t *lock) noexcept
{
    using Unlock = int (*)(pthread_rwlock_t *);
    static const Unlock nextUnlock = reinterpret_cast<Unlock>(::dlsym(RTLD_NEXT, "pthread_rwlock_unlock"));
    callOnce(beforeUnlock);
    return nextUnlock(lock);
}
