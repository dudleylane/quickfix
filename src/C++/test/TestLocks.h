#ifndef FIX_TEST_LOCKS_H
#define FIX_TEST_LOCKS_H

#include <functional>

namespace FIX
{
// Has this thread make a call once, as it is about to give back the next mutex or read-write lock. So a test can act
// while a thread holds a lock that only the library sees. The call has to outlive that.
void beforeNextUnlock(const std::function<void()> &call);
} // namespace FIX

#endif
