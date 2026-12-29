/* -*- C++ -*- */

/****************************************************************************
** Copyright (c) 2001-2014
**
** This file is part of the QuickFIX FIX Engine
**
** This file may be distributed under the terms of the quickfixengine.org
** license as defined by quickfixengine.org and appearing in the file
** LICENSE included in the packaging of this file.
**
** This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
** WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
**
** See http://www.quickfixengine.org/LICENSE for licensing information.
**
** Contact ask@quickfixengine.org if any conditions of this licensing are
** not clear to you.
**
****************************************************************************/

#ifndef FIX_UTILITY_H
#define FIX_UTILITY_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#ifdef _MSC_VER
#define PRAGMA_PUSH(x) __pragma(warning(push)) __pragma(warning(disable : x))
#define PRAGMA_POP __pragma(warning(pop))
#else
#define PRAGMA_PUSH(x)
#define PRAGMA_POP
#endif

#ifndef _MSC_VER
#include "Allocator.h"
#endif

// Build options that change inline code, generated per CMake build tree from QuickFIXBuildConfig.h.in
// and installed beside this header. A compile of these sources outside CMake, such as CI's syntax
// checks, has no build tree and keeps the defaults below.
#if __has_include("QuickFIXBuildConfig.h")
#include "QuickFIXBuildConfig.h"
#endif

#include "Except.h"

// ALLOCATOR backs FieldMap::Fields and both socket send queues. std::allocator is the default; the
// TBB allocator is the one alternative, chosen with -DENABLE_TBB_ALLOCATOR=ON and recorded in
// QuickFIXBuildConfig.h so consumers' inline code uses the library's choice (#33). Measured with pt
// against both (2026-10-06), no alternative beat std::allocator beyond noise, on the threaded
// transport or on message churn; TBB built messages up to 23% slower and used 8% more memory.
// Seven other switches inherited from upstream -- debug, new, Boost fast pool, mt, Boost pool, pool
// and bitmap -- had no option and no guard, so a consumer could silently disagree with the library;
// they are gone, and defining one is an error rather than a silent fallback (#69).
#if defined(ENABLE_DEBUG_ALLOCATOR) || defined(ENABLE_NEW_ALLOCATOR) || defined(ENABLE_BOOST_FAST_POOL_ALLOCATOR) ||   \
    defined(ENABLE_MT_ALLOCATOR) || defined(ENABLE_BOOST_POOL_ALLOCATOR) || defined(ENABLE_POOL_ALLOCATOR) ||          \
    defined(ENABLE_BITMAP_ALLOCATOR)
#error "This allocator switch was removed; use the default std::allocator or -DENABLE_TBB_ALLOCATOR=ON"
#endif

#if ENABLE_TBB_ALLOCATOR
#include <tbb/scalable_allocator.h>
#define ALLOCATOR tbb::scalable_allocator
#else
#define ALLOCATOR std::allocator
#endif

#ifdef _MSC_VER
/////////////////////////////////////////////
#include <Winsock2.h>
#include <direct.h>
#include <process.h>
#include <time.h>
#define INVALID_SOCKET_HANDLE INVALID_SOCKET
#define BIND_SOCKET_ERROR SOCKET_ERROR
#define LISTEN_SOCKET_ERROR SOCKET_ERROR
#define SET_SOCK_OPT_ERROR SOCKET_ERROR
/////////////////////////////////////////////
#else
/////////////////////////////////////////////
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#if defined(__SUNPRO_CC)
#include <sys/filio.h>
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#define INVALID_SOCKET_HANDLE -1
#define BIND_SOCKET_ERROR -1
#define LISTEN_SOCKET_ERROR -1
#define SET_SOCK_OPT_ERROR -1
/////////////////////////////////////////////
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <set>
#include <string>

namespace FIX
{
#ifdef _MSC_VER
typedef int socklen_t;
typedef SSIZE_T ssize_t;
typedef SOCKET socket_handle;
#else
typedef int socket_handle;
#endif

std::string error_strerror(decltype(errno) error_number);
std::string error_strerror();

#ifdef _MSC_VER
std::string error_wsaerror(int wsa_error_number);
std::string error_wsaerror();
#endif

void string_replace(const std::string &oldValue, const std::string &newValue, std::string &value);

extern "C"
{
    char *string_concat(const char *a, ...);
}

std::string string_toLower(const std::string &value);
std::string string_toUpper(const std::string &value);
std::string string_strip(const std::string &value);
std::set<std::string> string_split(const std::string &value, const char delimiter);

void socket_init();
void socket_term();
std::string socket_error();
int socket_bind(socket_handle socket, const char *hostname, int port);
/// Binds a connecting socket to an initiator's source: host a name, resolved as socket_connect() resolves its
/// destination, or an address, or empty for any; port 0 for one the system picks, and a fixed port with SO_REUSEADDR,
/// so that a reconnect can take it while this side's previous connection from it is in TIME_WAIT. Empty once bound,
/// else why not, for the session's event log.
std::string socket_bindSource(socket_handle socket, const std::string &host, int port);
/// Why connect() just failed on a socket bound to an initiator's source, from errno, for the session's event log.
std::string socket_sourceConnectError(const std::string &host, int port);
socket_handle socket_createAcceptor(int port, bool reuse = false);
/// Like socket_createAcceptor(port, reuse), bound to one local IPv4 address,
/// given as a literal or a host name.
socket_handle socket_createAcceptor(const std::string &address, int port, bool reuse = false);
socket_handle socket_createConnector();
int socket_connect(socket_handle s, const char *address, int port);
/// The same for a blocking socket, giving up after this many seconds, at least one, with ETIMEDOUT. The threaded
/// initiators give an attempt their session's LogonTimeout (#370).
int socket_connect(socket_handle s, const char *address, int port, int seconds);
socket_handle socket_accept(socket_handle s);
ssize_t socket_recv(socket_handle s, char *buf, size_t length);
ssize_t socket_send(socket_handle s, const char *msg, size_t length);
void socket_close(socket_handle s);
std::string socket_get_last_error();
bool socket_fionread(socket_handle s, int &bytes);
bool socket_disconnected(socket_handle s);
int socket_setsockopt(socket_handle s, int opt);
int socket_setsockopt(socket_handle s, int opt, int optval);
int socket_getsockopt(socket_handle s, int opt, int &optval);
#ifndef _MSC_VER
int socket_fcntl(int s, int opt, int arg);
int socket_getfcntlflag(int s, int arg);
int socket_setfcntlflag(int s, int arg);
#endif
void socket_setnonblock(socket_handle s);
bool socket_isValid(socket_handle socket);
#ifndef _MSC_VER
bool socket_isBad(int s);
#endif
void socket_invalidate(socket_handle &socket);
uint16_t socket_hostport(socket_handle socket);
const char *socket_hostname(socket_handle socket);
const char *socket_hostname(const char *name);
const char *socket_peername(socket_handle socket);
std::pair<socket_handle, socket_handle> socket_createpair();

tm time_gmtime(const time_t *t);
tm time_localtime(const time_t *t);

#if (_MSC_VER >= 1900)
typedef _beginthreadex_proc_type THREAD_START_ROUTINE;
#define THREAD_PROC unsigned int _stdcall
#elif (_MSC_VER > 0)
typedef unsigned int(_stdcall *THREAD_START_ROUTINE)(void *);
#define THREAD_PROC unsigned int _stdcall
#else
extern "C"
{
    typedef void *(THREAD_START_ROUTINE)(void *);
}
#define THREAD_PROC void *
#endif

#ifdef _MSC_VER
typedef HANDLE thread_id;
#else
typedef pthread_t thread_id;
#endif

bool thread_spawn(THREAD_START_ROUTINE func, void *var, thread_id &thread);
bool thread_spawn(THREAD_START_ROUTINE func, void *var);
void thread_join(thread_id thread);
void thread_detach(thread_id thread);
thread_id thread_self();
/// Whether thread is the calling thread. A thread cannot join itself: pthread_join fails with EDEADLK (#255).
bool thread_is_self(thread_id thread);

/// Marks the calling thread, while it lives, as one of a transport's own threads: its start() thread or a
/// threaded transport's accept or connection thread. Acceptor::stop and Initiator::stop do not wait for a
/// stop already running when called on such a thread, since that stop joins it (#174). transport is the
/// Acceptor or Initiator, as a pointer to that base.
class TransportThread
{
public:
    explicit TransportThread(const void *transport);
    ~TransportThread();
    TransportThread(const TransportThread &) = delete;
    TransportThread &operator=(const TransportThread &) = delete;

    static bool isOwnedBy(const void *transport);

private:
    const void *m_previous;
};

void process_sleep(double s);

std::string file_separator();
void file_mkdir(const char *path);
FILE *file_fopen(const char *path, const char *mode);
void file_fclose(FILE *file);
bool file_exists(const char *path);
void file_unlink(const char *path);
int file_rename(const char *oldpath, const char *newpath);
std::string file_appendpath(const std::string &path, const std::string &file);
} // namespace FIX

#if (_MSC_VER >= 1400)
#define HAVE_FSCANF_S 1
#define FILE_FSCANF fscanf_s
#else
#define FILE_FSCANF fscanf
#endif

#if (_MSC_VER >= 1400)
#define HAVE_SPRINTF_S 1
#define STRING_SPRINTF sprintf_s
#else
#define STRING_SPRINTF sprintf
#endif

#if (!defined(_MSC_VER) || (_MSC_VER >= 1300))
using std::abort;
using std::abs;
using std::atof;
using std::atoi;
using std::atol;
using std::exit;
using std::isdigit;
using std::labs;
using std::memcpy;
using std::memset;
using std::sprintf;
using std::strcmp;
using std::strerror;
using std::strftime;
using std::strlen;
using std::strtod;
using std::strtol;
#endif

#endif
