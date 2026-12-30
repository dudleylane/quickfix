// A caught exception is raised from the wrapper, once tryRubyException has returned (raiseCaught, ../quickfix.i).
// The raise never returns, so the wrapper first frees what SWIG made for the arguments ($cleanup), which SWIG_fail
// would otherwise reach at fail:. With nothing caught, SWIG_fail takes that path itself.
%define QUICKFIX_RUBY_EXCEPTION
%exception
{
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    $action
    return self;
  fail:
    return Qnil;
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
    }
    SWIG_fail;
  }
  redeliverKill();
}
%enddef

// Ruby has no counterpart to the -threads option the Python binding is built
// with, so the calls that can block on the engine or call back into Ruby release
// the GVL by hand: every method of Session, Initiator and Acceptor (../quickfix.i
// applies this around their headers), the transports' constructors and
// SynchronizedApplication's methods (below, #239), and the delete close() and the
// at_exit hook make (destroyTransport, below, #267); the callbacks take it back
// through the adapters below. Without it the thread Initiator#start and
// Acceptor#start create held the GVL for as long as the transport ran, and no
// other Ruby thread ran again (#102).
// With nothing caught, withoutGvl skipped the call: it never ran (#228). The
// wrapper frees what SWIG made for the arguments, delivers the interrupt that
// was pending (deliverSkippedInterrupt) and calls itself again ($wrapname), which
// converts the arguments afresh and tries again without the GVL.
// QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(decl) applies it to one declaration,
// and QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL to every declaration that follows.
%define QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(decl)
%exception decl
{
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    return withoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    $cleanup
    if(caught.caught)
    {
      raiseCaught(caught);
    }
    redeliverKill();
    deliverSkippedInterrupt();
    return $wrapname(argc, argv, self);
  }
  redeliverKill();
}
%enddef
%define QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR()
%enddef

QUICKFIX_RUBY_EXCEPTION

// A transport's constructor makes its sessions, and each calls onCreate through
// the application; a SynchronizedApplication's callbacks take its mutex. A
// threaded transport's connection thread holds that mutex while the "quickfix
// callbacks" thread runs the Ruby callback for it, which needs the GVL, so a
// constructor or SynchronizedApplication method that waited for the mutex
// holding the GVL never returned (#239). Their arguments are converted first,
// with the GVL -- RubyApplication::adapt and RubyLogFactory::adapt run in the
// typemaps -- and what a constructor calls back retakes it through the
// adapters. SWIG sets the new object's DATA_PTR inside $action, so without the
// GVL too. These classes have no mark function, and the GC frees no object this
// frame holds. The at_exit hook finds transports through ObjectSpace, and sees
// either no pointer -- its call raises, and it leaves the transport to its
// second pass (#224) -- or the finished transport, which _destroyTransport
// refuses until KeepsArguments has made its sessions (CONSTRUCTING in
// quickfix_ruby.rb), so the hook leaves that one to its second pass too.
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SocketAcceptor::SocketAcceptor)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SocketInitiator::SocketInitiator)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SSLSocketAcceptor::SSLSocketAcceptor)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SSLSocketInitiator::SSLSocketInitiator)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::ThreadedSocketAcceptor::ThreadedSocketAcceptor)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::ThreadedSocketInitiator::ThreadedSocketInitiator)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::ThreadedSSLSocketAcceptor::ThreadedSSLSocketAcceptor)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::ThreadedSSLSocketInitiator::ThreadedSSLSocketInitiator)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::onCreate)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::onLogon)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::onLogout)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::toAdmin)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::toApp)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::fromAdmin)
QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL_FOR(FIX::SynchronizedApplication::fromApp)

// block() runs the transport until it is stopped, so Ruby gets a way to end it:
// Thread#kill, or the threads being terminated at exit, stops the transport.
// That stop() is made by blockWithoutGvl's own thread, not through stop()'s
// wrapper, so once block() has returned, the transport is pinned if it is left
// running -- a threaded acceptor's block() returns once its listeners are
// started (#263) -- and otherwise its pin, if a poll() had left it running
// (#256), is released (QuickfixRunning, below).
%exception FIX::Initiator::block
{
  spawnerForRun();
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    return blockWithoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    }, *arg1);
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    // Nothing was caught, so block() did not run: an interrupt was pending when
    // rb_thread_call_without_gvl2 was called, and it returns without running the
    // call then (#219). Return false so Quickfix::Initiator#block retries, where
    // the Ruby VM first delivers a pending Thread#kill or raise -- ending the
    // thread, which a skip here is meant to allow -- and otherwise clears the
    // interrupt, so a routine one does not leave the transport silently unstarted.
    return Qfalse;
  }
  QuickfixRunning::settleAfterBlock(self, arg1);
  redeliverKill();
}

%exception FIX::Acceptor::block
{
  spawnerForRun();
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    return blockWithoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    }, *arg1);
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    // Nothing was caught, so block() did not run: an interrupt was pending when
    // rb_thread_call_without_gvl2 was called, and it returns without running the
    // call then (#219). Return false so Quickfix::Acceptor#block retries, where
    // the Ruby VM first delivers a pending Thread#kill or raise -- ending the
    // thread, which a skip here is meant to allow -- and otherwise clears the
    // interrupt, so a routine one does not leave the transport silently unstarted.
    return Qfalse;
  }
  QuickfixRunning::settleAfterBlock(self, arg1);
  redeliverKill();
}

// stop() on a threaded transport joins the connection threads, whose callbacks run on "quickfix
// callbacks" threads, which need the GVL. rb_thread_call_without_gvl2 skips the call when an
// interrupt is already pending (the #219 condition), and the generic wrapper would then run stop() with
// the GVL HELD, so the join waits on a callbacks thread that waits for the GVL the join holds -- a deadlock
// (#220). So stop() returns false when withoutGvl skips it, for
// Quickfix::Initiator#stop / Acceptor#stop to retry like block(): the Ruby VM delivers a pending kill or
// raise, or clears a benign interrupt, at the loop edge, and the next attempt runs GVL-released, where
// the callbacks threads run and the join completes. Not block()'s unblock path -- stop() needs no stopper
// thread and must not set WithoutGvl::unblocked, which withGvl reads to drop callbacks on the thread.
// A stop() that ran settles the transport's pin (#256, #263), with the GVL held since it returned: it releases the pin
// of a transport it left stopped, unless it ran on one of the transport's own threads, which it could not join (#269).
// Whether it did is known only where the stop() runs: a stop() made from a worker's callback runs on the engine thread
// waiting for that callback (#266). So ownStop is set there, before the engine call (QuickfixRunning::afterStop).
// In a forked process it passes over a transport of the program's, whose connections it would shut down (#337).
%exception FIX::Initiator::stop
{
  if (QuickfixPins::inherited(arg1))
  {
    return Qnil;
  }
  bool ownStop = false;
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    return withoutGvl([&]() mutable -> VALUE
    {
      ownStop = QuickfixRunning::isOwnThreadServingCall(arg1);
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    return Qfalse;
  }
  QuickfixRunning::afterStop(self, arg1, ownStop);
  redeliverKill();
}

%exception FIX::Acceptor::stop
{
  if (QuickfixPins::inherited(arg1))
  {
    return Qnil;
  }
  bool ownStop = false;
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    return withoutGvl([&]() mutable -> VALUE
    {
      ownStop = QuickfixRunning::isOwnThreadServingCall(arg1);
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    return Qfalse;
  }
  QuickfixRunning::afterStop(self, arg1, ownStop);
  redeliverKill();
}

// poll() drives one reactor pass without the GVL -- the generic %exception releases it for every
// Acceptor/Initiator/Session method -- so, like block(), the transport is registered while it runs:
// close() and the at_exit hook would otherwise free it under a running poll(), or under a callback
// poll() is delivering, on another thread (#214). It needs no unblock thread (poll() returns on its
// own), so it registers around the generic without-GVL body rather than through blockWithoutGvl.
// arg1 is the FIX::Initiator*/FIX::Acceptor* that destroyTransport and _*Blocking also test by.
// A skipped poll() is tried again as the generic wrapper tries any call (#228); the registration ends with the
// skipped attempt, and the next attempt registers again.
// A threaded initiator's first poll() starts connection threads that outlive the call, so once it has run, the
// initiator is pinned if it is left running (#256; QuickfixRunning, below). Not inside the call's registration,
// where a raise from Ruby's C API would skip its destructor, but with the GVL held since the call returned, so no
// close() on another thread can have deleted the initiator in between. A refused or raising poll() pins nothing,
// and leaves the pin as it was.
%exception FIX::Initiator::poll
{
  spawnerForRun();
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BlockingRegistration registration(arg1, true);
    return withoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    $cleanup
    if(caught.caught)
    {
      raiseCaught(caught);
    }
    redeliverKill();
    deliverSkippedInterrupt();
    return $wrapname(argc, argv, self);
  }
  QuickfixRunning::pinIfRunning(self, arg1);
  redeliverKill();
}

%exception FIX::Acceptor::poll
{
  spawnerForRun();
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BlockingRegistration registration(arg1, true);
    return withoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    $cleanup
    if(caught.caught)
    {
      raiseCaught(caught);
    }
    redeliverKill();
    deliverSkippedInterrupt();
    return $wrapname(argc, argv, self);
  }
  redeliverKill();
}

// An Application, LogFactory or Log implemented in Ruby is handed to the engine
// behind an adapter that takes the GVL before calling it.
%typemap(in) FIX::Application & (void *argp = 0, int res = 0) {
  res = SWIG_ConvertPtr($input, &argp, $descriptor(FIX::Application *), 0);
  if (!SWIG_IsOK(res)) {
    SWIG_exception_fail(SWIG_ArgError(res), Ruby_Format_TypeError("", "FIX::Application &", "$symname", $argnum, $input));
  }
  if (!argp) {
    SWIG_exception_fail(SWIG_ValueError, Ruby_Format_TypeError("invalid null reference ", "FIX::Application &", "$symname", $argnum, $input));
  }
  $1 = &RubyApplication::adapt(*reinterpret_cast<FIX::Application *>(argp));
}

%typemap(out) FIX::Application & {
  $result = SWIG_NewPointerObj(SWIG_as_voidptr(&RubyApplication::unadapt(*$1)), $descriptor(FIX::Application *), 0);
  if (Swig::Director *director = dynamic_cast<Swig::Director *>(&RubyApplication::unadapt(*$1))) {
    $result = director->swig_get_self();
  }
}

// LogFactory#destroy is handed the Log its create returned -- the director's own Ruby object -- not a fresh proxy, so
// a factory can match it to what it kept (#205). Only LogFactory#destroy takes a FIX::Log* into a director.
%typemap(directorin) FIX::Log * {
  $input = SWIG_NewPointerObj(SWIG_as_voidptr($1), $descriptor(FIX::Log *), 0);
  if (Swig::Director *director = dynamic_cast<Swig::Director *>($1)) {
    $input = director->swig_get_self();
  }
}

%typemap(in) FIX::LogFactory & (void *argp = 0, int res = 0) {
  res = SWIG_ConvertPtr($input, &argp, $descriptor(FIX::LogFactory *), 0);
  if (!SWIG_IsOK(res)) {
    SWIG_exception_fail(SWIG_ArgError(res), Ruby_Format_TypeError("", "FIX::LogFactory &", "$symname", $argnum, $input));
  }
  if (!argp) {
    SWIG_exception_fail(SWIG_ValueError, Ruby_Format_TypeError("invalid null reference ", "FIX::LogFactory &", "$symname", $argnum, $input));
  }
  $1 = &RubyLogFactory::adapt(*reinterpret_cast<FIX::LogFactory *>(argp));
}

%{
#include <Acceptor.h>
#include <Application.h>
#include <Initiator.h>
#include <Log.h>
#include <ruby/thread.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <thread>
#include <vector>
#include <cstdio>
#include <pthread.h>
#include <unistd.h>

// Exported by libruby, but declared only in its internal headers.
extern "C" int ruby_thread_has_gvl_p(void);

// The process that runs a transport owns it (#337; ../quickfix.i).
namespace QuickfixPins
{
template <class Transport> void own(const Transport *transport, bool polled);
}

namespace
{
struct WithoutGvl
{
  std::function<VALUE()> *call;
  std::function<void()> *unblock;
  VALUE result = Qnil;
  std::exception_ptr error;
  bool ran = false;
  std::atomic<bool> unblocked{false};
};

// The call this thread made without the GVL, if any.
thread_local WithoutGvl *t_withoutGvl = nullptr;

// A threaded transport's callback runs on a "quickfix callbacks" thread while the thread that made it waits, holding
// the engine's locks (#104, below). On the callbacks thread, the dispatch whose callback it is running, innermost
// first; on the waiting thread, the dispatch whose handed-back call it is running (#266).
struct Dispatch;
thread_local Dispatch *t_runningDispatch = nullptr;
thread_local Dispatch *t_servingDispatch = nullptr;
void *handOffWithoutGvl(void *p);

// A thread-local test seam (#220, #228): makes the next t_forcedGvlSkips withoutGvl calls on this thread
// leave their call unrun, exactly as rb_thread_call_without_gvl2 does when an interrupt is already pending
// on the thread. Quickfix._forceNextGvlSkip sets it; withoutGvl counts it down and acts on it. Test-only
// and inert unless called, like the _endView and s_landed hooks: it lets the tests drive the otherwise
// unforceable skip -- a deadlock on master, a return on the fixed tree -- through the real !w.ran branch.
thread_local unsigned t_forcedGvlSkips = 0;

// The calls withoutGvl has skipped in a row on this thread (#228): since one last ran, or since a skip's interrupt
// raised, which ends that call.
thread_local unsigned t_gvlSkips = 0;

void *runWithoutGvl(void *p)
{
  WithoutGvl *w = static_cast<WithoutGvl *>(p);
  WithoutGvl *outer = t_withoutGvl;
  t_withoutGvl = w;
  w->ran = true;
  try
  {
    w->result = (*w->call)();
  }
  catch (...)
  {
    w->error = std::current_exception();
  }
  t_withoutGvl = outer;
  return nullptr;
}

// Ruby calls this from another thread, holding its own locks, so it must not
// block.
void unblockWithoutGvl(void *p)
{
  WithoutGvl *w = static_cast<WithoutGvl *>(p);
  w->unblocked = true;
  (*w->unblock)();
}

}

// Makes call with the GVL released. rb_thread_call_without_gvl2 rather than
// rb_thread_call_without_gvl: it never raises, so no Ruby exception unwinds
// through the C++ frames here. It skips the call if an interrupt is already
// pending, and then this returns Qnil with the call not made. A skipped call
// never runs with the GVL held: one that waits there for a lock a callback holds,
// while the callback waits for the GVL, never returns (#220, #228). The wrapper
// takes it from there: block() and stop() return false for their Ruby method to
// try again, where the Ruby VM delivers the interrupt; every other wrapper
// delivers it and calls itself again (deliverSkippedInterrupt). t_forcedGvlSkips
// reproduces the skip for the tests: leave the call unrun, as a pending interrupt
// would. A call made from a callback a worker runs for a threaded transport runs
// on the thread that made the callback, not here (#266, handOffWithoutGvl).
VALUE withoutGvl(std::function<VALUE()> call, std::function<void()> unblock = {})
{
  WithoutGvl w{&call, &unblock};
  if (t_forcedGvlSkips > 0)
  {
    --t_forcedGvlSkips;
  }
  else
  {
    rb_thread_call_without_gvl2(t_runningDispatch ? handOffWithoutGvl : runWithoutGvl, &w,
                                unblock ? unblockWithoutGvl : nullptr, &w);
  }
  if (!w.ran)
  {
    ++t_gvlSkips;
    return Qnil;
  }
  t_gvlSkips = 0;
  if (w.error)
  {
    std::rethrow_exception(w.error);
  }
  return w.result;
}

// Thread#kill (and Thread#exit) reaches a callback's rb_protect not as an
// exception but as Ruby's fatal tag, and director:except used to take it for an
// error and end the process with status 1 (#147). The kill may not unwind the
// engine's C++ frames either, so the callback returns as if it had finished,
// with the kill still in $!: the transport this thread runs is stopped, as
// Ruby's unblock function would have stopped it, no further callback runs on the
// thread, and the kill goes on once the thread is out of the engine -- where the
// wrapper of the method Ruby called would raise (QUICKFIX_RUBY_EXCEPTION), or
// after a worker's callback. Ruby marks a thread when a kill first lands
// and ignores a second Thread#kill, and unwinding a killed thread needs $! to
// hold the tag, which rb_set_errinfo refuses to set; so the kill is never
// cleared, and goes on with rb_jump_tag.
namespace
{
// vm_core.h's TAG_FATAL, the tag Ruby ends a killed thread with.
const int killTag = 8;
// vm_core.h's TAG_RAISE, the tag a raised exception unwinds with (Quickfix._toItsEnd).
const int raiseTag = 6;
thread_local bool t_deferredKill = false;
}

// A per-thread depth count of the Ruby callbacks running on this thread, bumped
// around every callback withGvl runs and each one a worker runs.
// quickfix_ruby.rb's #close reads it through _inCallback and refuses when it is
// nonzero: deleting a transport under a callback's own stack is a use-after-free
// (#207). Each guard is destroyed before workerLoop's rb_jump_tag and before
// withGvl rethrows a C++ exception, so a raise or a Thread#kill cannot leave the
// count stuck -- a stuck count would make #close raise for ever on the thread.
thread_local int t_inCallback = 0;
struct InCallbackGuard
{
  InCallbackGuard() { ++t_inCallback; }
  ~InCallbackGuard() { --t_inCallback; }
  InCallbackGuard(const InCallbackGuard &) = delete;
  InCallbackGuard &operator=(const InCallbackGuard &) = delete;
};
VALUE inCallback(VALUE) { return t_inCallback > 0 ? Qtrue : Qfalse; }

// What Quickfix._forceNextGvlSkip's block left for deliverSkippedInterrupt to run, standing in for a trap
// handler or another thread run while an interrupt is delivered (#228). A GC root (registered at init);
// only the thread that set it runs it.
static VALUE s_gvlSkipHook = Qnil;
thread_local bool t_gvlSkipHookSet = false;

// Sets the test seam (#220, #228): the next count withoutGvl calls on this thread (one by default) leave
// their call unrun, as a pending interrupt makes rb_thread_call_without_gvl2 do; a block given runs at the
// first skip a wrapper delivers. Test-only, like inCallback above.
VALUE forceNextGvlSkip(int argc, VALUE *argv, VALUE)
{
  VALUE count = Qnil;
  rb_scan_args(argc, argv, "01", &count);
  t_forcedGvlSkips = NIL_P(count) ? 1 : NUM2UINT(count);
  t_gvlSkipHookSet = rb_block_given_p();
  s_gvlSkipHook = t_gvlSkipHookSet ? rb_block_proc() : Qnil;
  return Qnil;
}

// A callback is handed its Message as a proxy that owns nothing and points at the engine's own
// object, which the engine reuses on the next parse or frees when the thread exits; the views taken
// from it (its header, trailer, groups) point into that same object. Neither outlives the callback,
// yet nothing ended one the Ruby code kept past the callback, so it read the next message or freed
// memory (#199). Each running callback gets a frame on the callback thread's C stack: a director:in
// flags the Message proxy into it, the view typemaps add the views taken from the proxy (through
// views of views), and the frame ends them all when the callback returns -- so a kept proxy or view
// raises ObjectPreviouslyDeleted instead. The frame lives on the stack, so the GC marks its proxy
// (and, through the proxy, its views); it is destroyed where InCallbackGuard is, before any
// rb_jump_tag, so it ends them on the normal, deferred-kill and C++-exception paths alike. The end
// is quickfixEndView alone -- it only nulls a pointer, calling nothing that allocates, raises or
// checks for interrupts, so it needs no redelivery and cannot land a tag the callback path drops.
bool quickfixEndView(VALUE view); // with the view machinery below
static ID quickfixCallbackRootId = 0;  // @quickfixCallbackRoot: the proxy a view came from, through views of views
static ID quickfixCallbackViewsId = 0; // @quickfixCallbackViews: a proxy's list of views, ended with it on return

struct CallbackFrame;
thread_local CallbackFrame *t_callbackFrame = nullptr;
struct CallbackFrame
{
  VALUE proxy = Qnil;
  CallbackFrame *outer;
  CallbackFrame() : outer(t_callbackFrame) { t_callbackFrame = this; }
  ~CallbackFrame()
  {
    t_callbackFrame = outer;
    if (proxy == Qnil)
      return;
    VALUE views = rb_attr_get(proxy, quickfixCallbackViewsId);
    if (RB_TYPE_P(views, T_ARRAY))
      for (long i = 0; i < RARRAY_LEN(views); ++i)
        quickfixEndView(RARRAY_AREF(views, i));
    quickfixEndView(proxy);
  }
  CallbackFrame(const CallbackFrame &) = delete;
  CallbackFrame &operator=(const CallbackFrame &) = delete;
};

// A director:in calls this with the Message proxy it just made, to flag it into the running callback.
// Each callback takes one Message, so one frame sees one proxy. A proxy made with no frame running --
// none of the Application callbacks -- is left unflagged, as before.
void quickfixBeginCallbackProxy(VALUE proxy)
{
  if (!t_callbackFrame)
    return;
  t_callbackFrame->proxy = proxy;
  rb_ivar_set(proxy, quickfixCallbackRootId, proxy);
}

// The one place a view's owner is set (#194): it also ties the view to the callback proxy its owner
// belongs to, if any, so the callback ends it (#199). The flag is on the Ruby proxy object, never a
// C++ address, so a view of the script's own message -- a different object that may alias the
// callback proxy's C++ Message on an outbound send -- is never tied, and survives.
void quickfixOwnView(VALUE view, VALUE owner)
{
  rb_iv_set(view, "@quickfixOwner", owner);
  VALUE root = rb_attr_get(owner, quickfixCallbackRootId);
  if (!RTEST(root))
    return;
  rb_ivar_set(view, quickfixCallbackRootId, root);
  VALUE views = rb_attr_get(root, quickfixCallbackViewsId);
  if (!RB_TYPE_P(views, T_ARRAY))
  {
    views = rb_ary_new();
    rb_ivar_set(root, quickfixCallbackViewsId, views);
  }
  rb_ary_push(views, view);
}

bool deferKill(VALUE error)
{
  if (!FIXNUM_P(error) || FIX2INT(error) != killTag)
  {
    return false;
  }
  t_deferredKill = true;
  if (t_withoutGvl && !t_withoutGvl->unblocked && *t_withoutGvl->unblock)
  {
    t_withoutGvl->unblocked = true;
    (*t_withoutGvl->unblock)();
  }
  return true;
}

// With the GVL, where a longjmp leaves no C++ frame that needs unwinding.
void redeliverKill()
{
  if (!t_deferredKill)
  {
    return;
  }
  t_deferredKill = false;
  if (rb_errinfo() != INT2FIX(killTag))
  {
    rb_raise(rb_eThreadError, "quickfix: a Thread#kill that landed in a callback was lost before it could be delivered");
  }
  rb_jump_tag(killTag);
}

// The most skips in a row a wrapper tries again through (#228). Each attempt first delivers what was pending, which
// clears it, so a few in a row is already rare; past this the wrapper raises rather than call itself without end.
const unsigned maxGvlSkips = 100;

// With the GVL, in a wrapper whose call withoutGvl skipped, once it has freed what SWIG made for the arguments (#228):
// delivers the interrupt that was pending, and returns for the wrapper to call itself again. A Thread#raise or
// Thread#kill goes on from here, with the call never made. A signal's trap handler, a switch to another thread or a
// postponed job runs here and is done. Anything may run here, closing the transport or ending the view the call
// was for, so the wrapper converts its arguments afresh rather than use the ones it had. The count of skips in a row
// is put aside while it runs: a raise ends the call and leaves none counted, the calls a trap handler makes count
// their own, and the count is put back for the call tried again only once delivery returns.
void deliverSkippedInterrupt()
{
  if (t_gvlSkips > maxGvlSkips)
  {
    unsigned skips = t_gvlSkips;
    t_gvlSkips = 0;
    t_forcedGvlSkips = 0;
    t_gvlSkipHookSet = false;
    s_gvlSkipHook = Qnil;
    rb_raise(rb_eThreadError, "quickfix: a call was skipped %u times in a row by a pending interrupt", skips);
  }
  const unsigned skips = t_gvlSkips;
  t_gvlSkips = 0;
  if (t_gvlSkipHookSet)
  {
    t_gvlSkipHookSet = false;
    VALUE hook = s_gvlSkipHook;
    s_gvlSkipHook = Qnil;
    rb_funcall(hook, rb_intern("call"), 0);
  }
  rb_thread_check_ints();
  t_gvlSkips = skips;
}

// block() without the GVL. When Ruby asks the thread to stop, a thread of its
// own calls stop(true) -- the unblock function may not block, and stop() takes
// engine locks -- and block() returns once the transport has stopped. That
// thread never enters Ruby, and is joined before this returns.
// The transports a block() or poll() call is running, which may not be deleted while it runs: close()
// and the at_exit hook delete through destroyTransport, which refuses while isBlocking, and
// _closeTransport waits while _acceptorBlocking/_initiatorBlocking report it. Both calls run the
// transport without the GVL, so a delete on another thread would free it under the running call -- or
// under a callback the call is delivering -- a use after free, as destroying a transport in C++ is
// (#214). A count, not a set: two poll()s, or a poll() during a block(), can register the same
// transport at once, and a set would drop it when the first of them ended.
std::mutex g_blockingMutex;
std::map<const void *, int> g_blocking;

bool isBlocking(const void *transport)
{
  std::lock_guard<std::mutex> lock(g_blockingMutex);
  return g_blocking.count(transport) != 0;
}

// Registered while the GVL is held, before the call releases it, so no delete on another thread can
// fall between the release and the registration. The guard unregisters however the call is left: a
// return, a C++ exception from a raising callback, or a Thread#kill redelivered as one (#147).
struct BlockingRegistration
{
  const void *transport;
  template <typename Transport> explicit BlockingRegistration(const Transport *t, bool polled = false) : transport(t)
  {
    QuickfixPins::own(t, polled);
    std::lock_guard<std::mutex> lock(g_blockingMutex);
    ++g_blocking[transport];
  }
  ~BlockingRegistration()
  {
    std::lock_guard<std::mutex> lock(g_blockingMutex);
    if (--g_blocking[transport] <= 0)
    {
      g_blocking.erase(transport);
    }
  }
  BlockingRegistration(const BlockingRegistration &) = delete;
  BlockingRegistration &operator=(const BlockingRegistration &) = delete;
};

template <typename Transport>
VALUE blockWithoutGvl(std::function<VALUE()> call, Transport &transport)
{
  BlockingRegistration registration(&transport);
  std::thread stopper;
  struct Join
  {
    std::thread &thread;
    ~Join()
    {
      if (thread.joinable())
      {
        thread.join();
      }
    }
  } join{stopper};
  return withoutGvl(std::move(call),
                    [&]()
                    {
                      if (!stopper.joinable())
                      {
                        stopper = std::thread([&transport]() { transport.stop(true); });
                      }
                    });
}

VALUE isInitiatorBlocking(VALUE, VALUE object)
{
  void *pointer = 0;
  return SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, SWIGTYPE_p_FIX__Initiator, 0)) && pointer && isBlocking(pointer)
             ? Qtrue
             : Qfalse;
}
VALUE isAcceptorBlocking(VALUE, VALUE object)
{
  void *pointer = 0;
  return SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, SWIGTYPE_p_FIX__Acceptor, 0)) && pointer && isBlocking(pointer)
             ? Qtrue
             : Qfalse;
}

// A thread Ruby did not create -- a threaded transport's connection thread, or its acceptor's or initiator's own --
// cannot enter Ruby at all, so its callbacks run on a Ruby thread made for them, "quickfix callbacks", while it waits
// (#104). Each such engine thread has one of its own, its worker, made at the thread's first callback and ended once
// the thread has ended. Callbacks from different engine threads therefore run on different Ruby threads, and may
// overlap, as they do in C++ and Python, where each runs on the thread that made it; one SynchronizedApplication
// serving every transport still runs an Application's callbacks one at a time. When one Ruby thread ran them all, a
// callback waited its turn while its engine thread held its session's locks (below), so a callback that sent on another
// session could wait for a lock whose owner waited for that same Ruby thread, and the process hung
// (GHSA-pf7j-4cr3-mqpg). Only a Ruby thread can make a Ruby thread, so one more, "quickfix spawner", started with the
// first adapter, makes each worker. When none can be made, it runs the callback itself rather than skip it. Once a
// worker has ended -- killed, or ended by Ruby at exit -- its engine thread's later callbacks are skipped, and once the
// spawner has ended, so are those of an engine thread with no worker, as a stopped transport thread's are. What a
// skipped callback means is the adapter's to say (RubyApplication::needs, #323).
// The waiting thread keeps the engine's locks it holds: a SynchronizedApplication's around its callbacks, and the
// session's around a Log's. Both are recursive, and in C++, where the callback runs on that thread, an engine call the
// callback makes -- a reply sent from fromApp -- takes them again. Made on the Ruby thread, the call waited for them
// while their owner waited for the callback, and the process hung (#266). So the worker hands such a call back to the
// waiting thread, which runs it (handOffWithoutGvl), and a callback the call makes there comes back to the worker,
// which runs it as one of its own while it waits.
namespace
{
struct Dispatch
{
  const std::function<void()> *callback;
  std::exception_ptr error;
  bool done = false;
  // Whether the callback was begun. One that a kill lands in counts as finished (#147).
  bool ran = false;
  // A call the callback made, handed to the waiting thread, and whether that thread has run it (#266).
  WithoutGvl *call = nullptr;
  bool callDone = false;
  // A callback the call made on the waiting thread, sent back for the worker to run while it waits for the call.
  Dispatch *nested = nullptr;
  // Notified, under g_dispatchMutex, of each change above. Only the two threads this dispatch concerns wait on it --
  // the one waiting for the callback, and the worker waiting for a call it handed over -- where one variable for every
  // dispatch woke every waiting connection thread at each step, and each reply takes several (#266). The waiter
  // destroys it on return, which it can only reach once the notifying thread has let go of g_dispatchMutex.
  std::condition_variable changed;
};

// An engine thread's worker. The engine thread holds it through its WorkerHandle, and so does the spawner's queue
// until the worker's Ruby thread is made, and then that thread until it ends; the last to let go frees it. All of it
// is under g_dispatchMutex.
struct Worker
{
  enum State
  {
    Unstarted, // no Ruby thread: none asked for yet, or the spawner could not make one
    Queued,    // in the spawner's queue
    Running,   // its Ruby thread runs
    Ended      // its Ruby thread has ended
  } state = Unstarted;
  // The callback its engine thread waits to have run, until the Ruby thread takes it, and then the one it has taken.
  Dispatch *pending = nullptr;
  Dispatch *running = nullptr;
  // The engine thread has ended, so the Ruby thread ends.
  bool closed = false;
  // Ruby woke the Ruby thread to deliver an interrupt.
  bool woken = false;
  // The engine thread's, and the queue's or the Ruby thread's.
  int refs = 1;
  // Notified of each change above, for the Ruby thread waiting for one.
  std::condition_variable changed;
};

std::mutex g_dispatchMutex;
// The workers waiting for the spawner to make their Ruby threads, and the one it is making.
std::deque<Worker *> g_spawnQueue;
Worker *g_spawning = nullptr;
std::condition_variable g_spawnQueued;
bool g_spawnerRunning = false;
bool g_spawnerWoken = false;

// Why a callback was skipped, as withGvl returns it.
const char *const threadIsEnding = "the thread that runs its transport is being ended";
const char *const workerHasEnded = "the Ruby thread that ran its connection's callbacks has ended";
const char *const spawnerHasEnded = "the Ruby thread that makes one for each connection's callbacks has ended";

// The engine thread's worker, let go of when the thread ends, which ends its Ruby thread.
struct WorkerHandle
{
  Worker *worker = nullptr;
  WorkerHandle() = default;
  ~WorkerHandle()
  {
    if (!worker)
    {
      return;
    }
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    worker->closed = true;
    worker->changed.notify_all();
    if (--worker->refs == 0)
    {
      delete worker;
    }
  }
  WorkerHandle(const WorkerHandle &) = delete;
  WorkerHandle &operator=(const WorkerHandle &) = delete;
};
thread_local WorkerHandle t_worker;

// The spawner, which runs a callback itself when no worker can be made for it (spawn, below). quickfix_ruby.rb refuses
// to stop a threaded transport there: the stop would wait for the transport's other engine threads, and one of them
// waiting for the spawner to make its worker would wait for that stop, as every one waited for every callback when one
// Ruby thread ran them all (#111). A worker's callback may stop a transport (#269): the stop runs on the engine thread
// waiting for that callback (#266), and the threads it waits for have workers of their own.
thread_local bool t_spawnerThread = false;
VALUE onSpawnerThread(VALUE) { return t_spawnerThread ? Qtrue : Qfalse; }

// With the GVL: runs a callback an engine thread waits to have run, as one of this thread's own, and lets the engine
// thread go on. The guard and the frame are destroyed before the caller's redeliverKill rb_jump_tag; a kill landing
// in the callback is deferred until then, so it cannot longjmp while they are alive.
void runDispatch(Dispatch *dispatch, Worker *worker)
{
  try
  {
    InCallbackGuard inCallbackGuard;
    CallbackFrame callbackFrame;
    t_runningDispatch = dispatch;
    dispatch->ran = true;
    (*dispatch->callback)();
  }
  catch (...)
  {
    dispatch->error = std::current_exception();
  }
  t_runningDispatch = nullptr;
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  dispatch->done = true;
  if (worker)
  {
    worker->running = nullptr;
  }
  dispatch->changed.notify_all();
}

// Without the GVL, on a worker: takes the callback its engine thread waits to have run, or returns none when Ruby
// wakes the worker to deliver an interrupt, or when the engine thread has ended.
void *waitForWork(void *p)
{
  Worker *worker = static_cast<Worker *>(p);
  std::unique_lock<std::mutex> lock(g_dispatchMutex);
  worker->changed.wait(lock, [worker]() { return worker->pending || worker->closed || worker->woken; });
  worker->woken = false;
  worker->running = worker->pending;
  worker->pending = nullptr;
  return worker->running;
}

void wakeWorker(void *p)
{
  Worker *worker = static_cast<Worker *>(p);
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  worker->woken = true;
  worker->changed.notify_all();
}

bool isClosed(Worker *worker)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  return worker->closed;
}

// Nothing with a destructor lives across a longjmp out of this frame: rb_thread_check_ints leaves it that way when the
// thread is killed, after which workerEnded lets go of whatever was waiting.
VALUE workerLoop(VALUE p)
{
  Worker *worker = reinterpret_cast<Worker *>(p);
  for (;;)
  {
    Dispatch *dispatch = static_cast<Dispatch *>(rb_thread_call_without_gvl2(waitForWork, worker, wakeWorker, worker));
    rb_thread_check_ints();
    if (dispatch)
    {
      runDispatch(dispatch, worker);
      redeliverKill();
    }
    else if (isClosed(worker))
    {
      return Qnil;
    }
  }
}

VALUE workerEnded(VALUE p)
{
  Worker *worker = reinterpret_cast<Worker *>(p);
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  worker->state = Worker::Ended;
  for (Dispatch *dispatch : {worker->running, worker->pending})
  {
    if (dispatch)
    {
      dispatch->done = true;
      dispatch->changed.notify_all();
    }
  }
  worker->running = nullptr;
  worker->pending = nullptr;
  if (--worker->refs == 0)
  {
    delete worker;
  }
  return Qnil;
}

VALUE workerMain(void *p)
{
  VALUE worker = reinterpret_cast<VALUE>(p);
  return rb_ensure(workerLoop, worker, workerEnded, worker);
}

// Without the GVL, on the spawner: takes the next worker to make, or returns none when Ruby wakes the spawner to
// deliver an interrupt.
void *waitForSpawn(void *)
{
  std::unique_lock<std::mutex> lock(g_dispatchMutex);
  g_spawnQueued.wait(lock, []() { return !g_spawnQueue.empty() || g_spawnerWoken; });
  g_spawnerWoken = false;
  if (g_spawnQueue.empty())
  {
    return nullptr;
  }
  g_spawning = g_spawnQueue.front();
  g_spawnQueue.pop_front();
  return g_spawning;
}

void wakeSpawner(void *)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  g_spawnerWoken = true;
  g_spawnQueued.notify_all();
}

// A test seam: the spawner fails to make the next s_forcedSpawnFailures workers, as rb_thread_create fails when no
// thread can be made. Quickfix._forceNextSpawnFailure sets it, and the spawner reads it, both with the GVL. Test-only
// and inert unless called, like _forceNextGvlSkip.
unsigned s_forcedSpawnFailures = 0;

VALUE forceNextSpawnFailure(int argc, VALUE *argv, VALUE)
{
  VALUE count = Qnil;
  rb_scan_args(argc, argv, "01", &count);
  s_forcedSpawnFailures = NIL_P(count) ? 1 : NUM2UINT(count);
  return Qnil;
}

struct Spawn
{
  Worker *worker;
  bool made = false;
};

// Under rb_protect, which catches what it raises: ThreadError when no thread can be made, and whatever naming the
// thread raises. Once made, the thread holds the queue's reference to the worker, and this touches it no more.
VALUE makeWorker(VALUE p)
{
  Spawn *spawn = reinterpret_cast<Spawn *>(p);
  if (s_forcedSpawnFailures > 0)
  {
    --s_forcedSpawnFailures;
    rb_raise(rb_eThreadError, "quickfix: a forced failure to make a callbacks thread");
  }
  VALUE thread = rb_thread_create(workerMain, spawn->worker);
  spawn->made = true;
  rb_funcall(thread, rb_intern("name="), 1, rb_str_new_cstr("quickfix callbacks"));
  return Qnil;
}

// With the GVL, on the spawner: makes the worker's Ruby thread, which then runs the callback its engine thread waits
// to have run. When no thread can be made, this runs the callback itself, so that it is not skipped for want of one,
// and leaves the worker Unstarted for the engine thread's next callback to try again. Meanwhile the spawner makes no
// other worker, so an engine thread waiting for one waits for that callback too, as every engine thread waited for
// every callback when one Ruby thread ran them all. After a kill has landed here, the callback is skipped, as those
// still queued are when the spawner ends.
void spawn(Worker *worker)
{
  {
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    worker->state = Worker::Running;
  }
  Spawn made{worker};
  int state = 0;
  rb_protect(makeWorker, reinterpret_cast<VALUE>(&made), &state);
  if (state && !deferKill(rb_errinfo()))
  {
    rb_set_errinfo(Qnil);
  }
  Dispatch *dispatch = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    g_spawning = nullptr;
    if (made.made)
    {
      return;
    }
    worker->state = Worker::Unstarted;
    // The queue's reference: the engine thread, waiting for the callback, still holds its own.
    --worker->refs;
    dispatch = worker->pending;
    worker->pending = nullptr;
    if (dispatch && t_deferredKill)
    {
      dispatch->done = true;
      dispatch->changed.notify_all();
      dispatch = nullptr;
    }
  }
  if (dispatch)
  {
    runDispatch(dispatch, nullptr);
  }
}

// Nothing with a destructor lives across a longjmp out of this frame, as in workerLoop.
VALUE spawnerLoop(VALUE)
{
  t_spawnerThread = true;
  for (;;)
  {
    Worker *worker = static_cast<Worker *>(rb_thread_call_without_gvl2(waitForSpawn, 0, wakeSpawner, 0));
    rb_thread_check_ints();
    if (worker)
    {
      spawn(worker);
      redeliverKill();
    }
  }
  return Qnil;
}

VALUE spawnerEnded(VALUE)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  g_spawnerRunning = false;
  if (g_spawning)
  {
    g_spawnQueue.push_front(g_spawning);
    g_spawning = nullptr;
  }
  for (Worker *worker : g_spawnQueue)
  {
    worker->state = Worker::Unstarted;
    if (Dispatch *dispatch = worker->pending)
    {
      dispatch->done = true;
      dispatch->changed.notify_all();
    }
    worker->pending = nullptr;
    --worker->refs;
  }
  g_spawnQueue.clear();
  return Qnil;
}

VALUE spawnerMain(void *) { return rb_ensure(spawnerLoop, Qnil, spawnerEnded, Qnil); }

VALUE g_spawnerThread = Qnil;
// Whether an adapter has asked for the spawner, in this process or in one it was forked from.
bool g_spawnerWanted = false;

// Whether a message refused for want of the spawner has been reported on stderr since it was last started, and whether
// one refused for want of this engine thread's worker has (RubyApplication::needs).
std::atomic<bool> s_spawnerReported{false};
thread_local bool t_workerReported = false;

// Whether Ruby has begun to end its threads, at exit. It tells each one there is then to end, and waits until none is
// left, so one made later would keep the process for ever (#334). Thread.new refuses to make it; rb_thread_create,
// which asks nothing, would not.
bool rubyEndsItsThreads() { return !RTEST(rb_funcall(rb_thread_main(), rb_intern("alive?"), 0)); }

// Called with the GVL, which serialises it. A program may have ended the last one (#323): the callbacks of a transport
// made or run after that need another. One made while Ruby ends its threads goes without.
void startSpawner()
{
  g_spawnerWanted = true;
  {
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    if (g_spawnerRunning)
    {
      return;
    }
  }
  if (rubyEndsItsThreads())
  {
    return;
  }
  static bool registered = false;
  if (!registered)
  {
    rb_gc_register_address(&g_spawnerThread);
    registered = true;
  }
  g_spawnerThread = rb_thread_create(spawnerMain, 0);
  {
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    g_spawnerRunning = true;
  }
  s_spawnerReported = false;
  rb_funcall(g_spawnerThread, rb_intern("name="), 1, rb_str_new_cstr("quickfix spawner"));
}

// With the GVL, first in the wrapper of each call that runs a transport, where a raise leaves nothing to unwind. The
// transport's adapters may have been made before this process was forked, which began it without a spawner (below), or
// before the program ended the one there was (#323).
void spawnerForRun()
{
  if (g_spawnerWanted)
  {
    startSpawner();
  }
}

// A process made with fork has a copy of all this, but of the threads it tells of only the one that forked. So there it
// begins afresh: no spawner, until the next adapter is made or the next transport is run, no worker waiting for one,
// and no engine thread waiting for the callback the forking thread may be running, whose engine calls it now makes
// itself. As a mere copy it counted the spawner as running: a threaded transport run there waited for it for ever at
// its first callback (#338), and so did the process at its exit, since destroying g_spawnQueued waits until each
// thread that waits on it has left (#336). The mutex can have been copied while an engine thread held it, and the queue
// while one changed it. So none of the three copies is used again, or destroyed: new ones take their places. This runs
// inside fork(), before Ruby has seen that it is in a new process, so it calls nothing of Ruby's.
void afterForkInChild()
{
  new (&g_dispatchMutex) std::mutex;
  new (&g_spawnQueued) std::condition_variable;
  new (&g_spawnQueue) std::deque<Worker *>;
  g_spawning = nullptr;
  g_spawnerRunning = false;
  g_spawnerWoken = false;
  g_spawnerThread = Qnil;
  t_spawnerThread = false;
  t_runningDispatch = nullptr;
}
[[maybe_unused]] const int forkHandler = pthread_atfork(nullptr, nullptr, afterForkInChild);

// On the waiting thread, without the GVL: runs a call the worker handed back (#266). A callback the call makes goes
// back to the worker through this dispatch, which the worker waits on, never reading its engine thread's next callback
// meanwhile. What the call throws is handed back with its result, as runWithoutGvl hands it back.
void runHandedCall(Dispatch &dispatch, WithoutGvl &w)
{
  Dispatch *outer = t_servingDispatch;
  t_servingDispatch = &dispatch;
  try
  {
    w.result = (*w.call)();
  }
  catch (...)
  {
    w.error = std::current_exception();
  }
  t_servingDispatch = outer;
}

// Waits for the engine thread's worker to run the callback, asking the spawner to make it first if need be, and
// meanwhile runs each call the callback hands back (#266). A callback a handed call makes goes to the thread that
// handed it, which waits for it. Returns why the callback was skipped, or null if it was not.
const char *dispatch(const std::function<void()> &callback)
{
  Dispatch dispatch{&callback};
  if (!t_servingDispatch && !t_worker.worker)
  {
    t_worker.worker = new Worker;
  }
  {
    std::unique_lock<std::mutex> lock(g_dispatchMutex);
    if (t_servingDispatch)
    {
      t_servingDispatch->nested = &dispatch;
      t_servingDispatch->changed.notify_all();
    }
    else
    {
      Worker *worker = t_worker.worker;
      if (worker->state == Worker::Ended)
      {
        return workerHasEnded;
      }
      if (worker->state == Worker::Unstarted && !g_spawnerRunning)
      {
        return spawnerHasEnded;
      }
      worker->pending = &dispatch;
      if (worker->state == Worker::Unstarted)
      {
        worker->state = Worker::Queued;
        ++worker->refs;
        g_spawnQueue.push_back(worker);
        g_spawnQueued.notify_all();
      }
      else
      {
        worker->changed.notify_all();
      }
    }
    for (;;)
    {
      dispatch.changed.wait(lock, [&]() { return dispatch.done || dispatch.call; });
      if (dispatch.done)
      {
        break;
      }
      WithoutGvl *call = dispatch.call;
      dispatch.call = nullptr;
      lock.unlock();
      runHandedCall(dispatch, *call);
      lock.lock();
      dispatch.callDone = true;
      dispatch.changed.notify_all();
    }
  }
  if (dispatch.error)
  {
    std::rethrow_exception(dispatch.error);
  }
  if (dispatch.ran)
  {
    return nullptr;
  }
  if (t_servingDispatch)
  {
    return threadIsEnding;
  }
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  return t_worker.worker->state == Worker::Ended ? workerHasEnded : spawnerHasEnded;
}

// With the GVL, on the worker, for a callback a handed-back call made (#266): runs it as runDispatch runs one.
// The waiting thread's withGvl sent it here without the checks withGvl makes on a thread that released the GVL, so
// they are made here: none runs once a kill has landed in a callback on this thread, or once Ruby has asked the call
// to stop. A kill that lands in this one stays deferred until the call's wrapper has returned from the call.
void *runNestedWithGvl(void *p)
{
  Dispatch *nested = static_cast<Dispatch *>(p);
  if (t_deferredKill || (t_withoutGvl && t_withoutGvl->unblocked))
  {
    return nullptr;
  }
  Dispatch *outer = t_runningDispatch;
  try
  {
    InCallbackGuard inCallbackGuard;
    CallbackFrame callbackFrame;
    t_runningDispatch = nested;
    nested->ran = true;
    (*nested->callback)();
  }
  catch (...)
  {
    nested->error = std::current_exception();
  }
  t_runningDispatch = outer;
  return nullptr;
}

// Without the GVL, on the worker, for a call a callback it runs made (#266): hands the call to the thread waiting
// for that callback, and waits until it has run, running whatever callback it makes there meanwhile. Like
// runWithoutGvl, it marks the call run, and is this thread's t_withoutGvl while it waits: Ruby's unblock function and
// a kill landing in a callback reach the call's own unblock through it.
void *handOffWithoutGvl(void *p)
{
  WithoutGvl *w = static_cast<WithoutGvl *>(p);
  WithoutGvl *outer = t_withoutGvl;
  t_withoutGvl = w;
  w->ran = true;
  Dispatch *dispatch = t_runningDispatch;
  {
    std::unique_lock<std::mutex> lock(g_dispatchMutex);
    dispatch->callDone = false;
    dispatch->call = w;
    dispatch->changed.notify_all();
    for (;;)
    {
      dispatch->changed.wait(lock, [dispatch]() { return dispatch->callDone || dispatch->nested; });
      Dispatch *nested = dispatch->nested;
      if (!nested)
      {
        break;
      }
      dispatch->nested = nullptr;
      lock.unlock();
      rb_thread_call_with_gvl(runNestedWithGvl, nested);
      lock.lock();
      nested->done = true;
      nested->changed.notify_all();
    }
  }
  t_withoutGvl = outer;
  return nullptr;
}
}

// An exception that escapes a Ruby callback, other than the FIX exceptions the
// engine expects, ends the process with status 1, as upstream's binding meant to.
// It called exit(1), which runs the process's static destructors -- the adapter
// tables below among them -- while the engine's threads still run, and they then
// called through freed adapters; Log and LogFactory let the exception unwind the
// engine instead (#112). This prints it as Ruby prints an uncaught exception,
// flushes Ruby's own buffers, and leaves with _exit, which runs no destructors.
// Called from director:except, with the GVL held.
[[noreturn]] void exitOnCallbackError(VALUE error)
{
  int state = 0;
  VALUE text = rb_protect([](VALUE e) { return rb_funcall(e, rb_intern("full_message"), 0); }, error, &state);
  if (state || !RB_TYPE_P(text, T_STRING))
  {
    rb_set_errinfo(Qnil);
    text = rb_protect([](VALUE e) { return rb_obj_as_string(e); }, error, &state);
  }
  if (!state && RB_TYPE_P(text, T_STRING))
  {
    fwrite(RSTRING_PTR(text), 1, RSTRING_LEN(text), stderr);
    if (RSTRING_LEN(text) == 0 || RSTRING_PTR(text)[RSTRING_LEN(text) - 1] != '\n')
    {
      fputc('\n', stderr);
    }
  }
  rb_protect([](VALUE) { rb_io_flush(rb_stdout); return Qnil; }, Qnil, &state);
  rb_protect([](VALUE) { rb_io_flush(rb_stderr); return Qnil; }, Qnil, &state);
  fflush(nullptr);
  _exit(1);
}

// Runs a callback into Ruby. A thread that holds the GVL calls straight through;
// one that released it in withoutGvl takes it back for the call, and skips the
// call once Ruby has asked that thread to stop, since the Ruby code would raise
// into director:except, which exits the process. A thread Ruby did not create
// hands the call to its worker. Returns why the callback was skipped, or null
// if it was not.
const char *withGvl(const std::function<void()> &callback)
{
  if (t_deferredKill)
  {
    return threadIsEnding;
  }
  if (ruby_thread_has_gvl_p())
  {
    InCallbackGuard inCallbackGuard;
    CallbackFrame callbackFrame;
    callback();
    return nullptr;
  }
  if (!ruby_native_thread_p())
  {
    return dispatch(callback);
  }
  if (t_withoutGvl && t_withoutGvl->unblocked)
  {
    return threadIsEnding;
  }

  struct Call
  {
    const std::function<void()> &callback;
    std::exception_ptr error;
  } call{callback};
  rb_thread_call_with_gvl(
      [](void *p) -> void *
      {
        Call *c = static_cast<Call *>(p);
        try
        {
          InCallbackGuard inCallbackGuard;
          CallbackFrame callbackFrame;
          c->callback();
        }
        catch (...)
        {
          c->error = std::current_exception();
        }
        return nullptr;
      },
      &call);
  if (call.error)
  {
    std::rethrow_exception(call.error);
  }
  return nullptr;
}

// The transport constructors running (#197; quickfix_ruby.rb's KeepsArguments and TransportViews.keep): how many on
// every thread (s_running) and on this one (t_running), and the sessions RubyApplication::onCreate has told the script
// of on this thread while one of its constructors runs (t_told). A constructor's callbacks run on the Ruby thread that
// called it (withGvl; one that a worker's callback calls is handed to its engine thread, whose callbacks come back to
// that worker), so these are that thread's. Thread-local, as t_runningDispatch is: a Ruby thread is one native thread
// here, as Init refuses M:N (#277). Touched only with the GVL held.
namespace QuickfixConstructions
{
unsigned long s_running = 0;
thread_local unsigned long t_running = 0;
thread_local std::vector<const void *> t_told;

// With the GVL, on the thread that runs the script's onCreate: it is told of session.
void told(const void *session)
{
  if (t_running > 0 && session)
  {
    t_told.push_back(session);
  }
}
} // namespace QuickfixConstructions

// One adapter per Ruby object, kept for the life of the process: an acceptor or
// initiator holds a reference to it, and Ruby gives no hook for when that ends.
// Created while the caller holds the GVL, which serialises the maps.
class RubyApplication : public FIX::Application
{
public:
  static FIX::Application &adapt(FIX::Application &application)
  {
    if (!dynamic_cast<Swig::Director *>(&application))
    {
      return application;
    }
    startSpawner();
    static std::map<FIX::Application *, std::unique_ptr<RubyApplication>> adapters;
    std::unique_ptr<RubyApplication> &adapter = adapters[&application];
    if (!adapter)
    {
      adapter.reset(new RubyApplication(application));
    }
    return *adapter;
  }

  static FIX::Application &unadapt(FIX::Application &application)
  {
    RubyApplication *adapter = dynamic_cast<RubyApplication *>(&application);
    return adapter ? adapter->m_application : application;
  }

  void onCreate(const FIX::SessionID &sessionID) override
  {
    // The session just made, which the registry holds from before onCreate (Session.cpp). Read before the GVL, as
    // onLogon reads it: the registry's lock needs no GVL.
    const void *session = FIX::Session::lookupSession(sessionID);
    withGvl([&]() {
      QuickfixConstructions::told(session);
      m_application.onCreate(sessionID);
    });
  }
  void onLogon(const FIX::SessionID &sessionID) override
  {
    // #204: pin the Ruby application while an acceptor session it serves is logged on, so the engine's
    // onLogout -- which ~SocketAcceptor runs from the GC for a session still logged on -- reaches a live
    // application rather than one the same GC pass has freed. Only an acceptor's destructor calls
    // onLogout: an initiator's does not, and a logged-on initiator can be torn down with no onLogout at
    // all (dropped and collected), so pinning its session would never be released -- a leak where
    // nothing crashed. The acceptor test is read before the GVL: lookupSession takes the registry's own
    // lock and needs no GVL, so there is no GVL-then-registry order to reason about.
    FIX::Session *session = FIX::Session::lookupSession(sessionID);
    bool acceptorSession = session && session->isAcceptor();
    needs("onLogon", withGvl([&]() {
      if (acceptorSession)
      {
        m_loggedOn.insert(sessionID);
        pinSelf();
      }
      m_application.onLogon(sessionID);
    }));
  }
  void onLogout(const FIX::SessionID &sessionID) override
  {
    // #204: the upcall runs first, then the pin is released once no acceptor session is left logged on --
    // after the Ruby onLogout has returned, never from under it. An onLogout for a session not in the set
    // -- an initiator's, which is never pinned -- erases nothing and leaves the pin as it was.
    withGvl([&]() {
      m_application.onLogout(sessionID);
      m_loggedOn.erase(sessionID);
      if (m_loggedOn.empty())
      {
        unpinSelf();
      }
    });
  }
  void toAdmin(FIX::Message &message, const FIX::SessionID &sessionID) override
  {
    const char *skipped = withGvl([&]() { m_application.toAdmin(message, sessionID); });
    if (skipped && isLogon(message))
    {
      needs("toAdmin", skipped);
    }
  }
  void toApp(FIX::Message &message, const FIX::SessionID &sessionID) EXCEPT(FIX::DoNotSend) override
  {
    needs("toApp", withGvl([&]() { m_application.toApp(message, sessionID); }));
  }
  void fromAdmin(const FIX::Message &message, const FIX::SessionID &sessionID)
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::RejectLogon) override
  {
    const char *skipped = withGvl([&]() { m_application.fromAdmin(message, sessionID); });
    if (skipped && isLogon(message))
    {
      needs("fromAdmin", skipped);
    }
  }
  void fromApp(const FIX::Message &message, const FIX::SessionID &sessionID)
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override
  {
    needs("fromApp", withGvl([&]() { m_application.fromApp(message, sessionID); }));
  }

private:
  explicit RubyApplication(FIX::Application &application) : m_application(application) {}

  // A callback that was skipped must not count as one that returned (#323). The application decides by its callback
  // whether a Logon is accepted, what it is sent with, and whether an application message goes out, and an application
  // message that fromApp has not seen has not arrived. So such a message is neither taken nor sent, and a session is
  // not on while the application has not been told: the session logs this and disconnects, as when its store fails, and
  // asks for the message again at its next logon, on a connection with a thread of its own. The other admin messages
  // go on without the application, so that a transport being stopped still exchanges its Logouts.
  static void needs(const char *callback, const char *skipped)
  {
    if (!skipped)
    {
      return;
    }
    const std::string reason = std::string(callback) + " was not called: " + skipped;
    // On stderr as well, once for each thread that has ended: the session's log may be the script's, and skipped too.
    // In one write: fprintf hands stderr, which has no buffer, 128 bytes at a time, and another thread's output could
    // stand in the middle of the line.
    if ((skipped == workerHasEnded && !std::exchange(t_workerReported, true)) ||
        (skipped == spawnerHasEnded && !s_spawnerReported.exchange(true)))
    {
      const std::string line = "quickfix: " + reason + ", so the session is disconnected\n";
      fwrite(line.data(), 1, line.size(), stderr);
    }
    throw FIX::IOException(reason);
  }

  static bool isLogon(const FIX::Message &message)
  {
    FIX::MsgType type;
    return message.getHeader().getFieldIfSet(type) && type == FIX::MsgType_Logon;
  }

  // #204: root the Ruby application object (the director's self) for as long as an acceptor session it
  // serves is logged on. rb_gc_register_address keeps the address of a VALUE as a GC root; m_self lives in this
  // adapter, which is heap-allocated and held for the life of the process in adapt()'s static map, so the
  // address is stable. Every caller is inside withGvl, so this and m_loggedOn run under the GVL and need
  // no further lock.
  void pinSelf()
  {
    if (m_pinned)
    {
      return;
    }
    if (Swig::Director *director = dynamic_cast<Swig::Director *>(&m_application))
    {
      m_self = director->swig_get_self();
      rb_gc_register_address(&m_self);
      m_pinned = true;
    }
  }

  void unpinSelf()
  {
    if (!m_pinned)
    {
      return;
    }
    rb_gc_unregister_address(&m_self);
    m_self = Qnil;
    m_pinned = false;
  }

  FIX::Application &m_application;
  std::set<FIX::SessionID> m_loggedOn;
  VALUE m_self = Qnil;
  bool m_pinned = false;
};

class RubyLog : public FIX::Log
{
public:
  explicit RubyLog(FIX::Log &log) : m_log(log) {}

  FIX::Log &log() { return m_log; }

  void clear() override
  {
    withGvl([&]() { m_log.clear(); });
  }
  void backup() override
  {
    withGvl([&]() { m_log.backup(); });
  }
  void onIncoming(const std::string &value) override
  {
    withGvl([&]() { m_log.onIncoming(value); });
  }
  void onOutgoing(const std::string &value) override
  {
    withGvl([&]() { m_log.onOutgoing(value); });
  }
  void onEvent(const std::string &value) override
  {
    withGvl([&]() { m_log.onEvent(value); });
  }

private:
  FIX::Log &m_log;
};

// The engine keeps each Log a factory creates until it destroys it, but nothing kept the script's Log, and the GC freed
// it under the engine (#205). The binding keeps it: its Ruby object, by the factory's director and then by the C++ Log
// the engine holds, counted per Log (a factory may return one Log for several sessions). It keeps them in C++, where no
// script can reach them (#275): kept on the factory's own object, as they were, a factory frozen, or whatever it held
// frozen, made the keep or the release raise, and the raise unwound the engine's frames from inside a constructor or a
// destructor, by longjmp. The GC marks the objects through s_holder, a GC root whose mark function walks the map; it
// is not write-barrier protected, so incremental and minor GCs mark it again. Touched only with the GVL held, as
// withGvl holds it. keep and release call nothing in Ruby, so neither raises into Ruby, and no GC runs while they
// change the map.
namespace QuickfixLogs
{
struct Kept
{
  VALUE object = Qnil;
  unsigned long count = 0;
};
static std::map<const FIX::LogFactory *, std::map<const FIX::Log *, Kept>> s_kept;

static void mark(void *)
{
  for (auto &factory : s_kept)
  {
    for (auto &log : factory.second)
    {
      rb_gc_mark(log.second.object);
    }
  }
}

// Hidden (no class), so no script can reach it either. Its data is the map, so that the GC calls mark at all.
static const rb_data_type_t s_holderType = {"quickfix kept logs", {mark, nullptr, nullptr, nullptr, {nullptr}},
                                            nullptr, nullptr, 0};
static VALUE s_holder = Qnil;

// Gives a Log's Ruby object back the ownership its factory's create disowned, with SWIG's own inverse, so collecting it
// deletes the C++ director the engine is done with (#213). swig_release_ownership returns what create recorded;
// SWIG_Ruby_AcquirePtr writes dfree unconditionally, so only re-own when there is a record (datafree non-null) -- a
// borrowed Log a factory never owned keeps dfree 0 and is not double-freed.
static void reown(FIX::LogFactory &factory, FIX::Log *log, VALUE object)
{
  if (Swig::Director *director = dynamic_cast<Swig::Director *>(&factory))
  {
    swig_ruby_owntype own = director->swig_release_ownership(log);
    if (own.datafree)
    {
      SWIG_Ruby_AcquirePtr(object, own);
    }
  }
}

// Keeps log, which factory's create has just returned. Only the insert can fail, with std::bad_alloc: then the Log goes
// back to Ruby unkept, re-owned as a last release re-owns it, and the exception fails the create, so the engine never
// holds a Log the binding does not keep. A Log kept already is only counted, which allocates nothing.
static void keep(FIX::LogFactory &factory, FIX::Log *log)
{
  Swig::Director *director = dynamic_cast<Swig::Director *>(log);
  if (!director)
  {
    return;
  }
  try
  {
    Kept &kept = s_kept[&factory][log];
    if (kept.count == 0)
    {
      kept.object = director->swig_get_self();
    }
    ++kept.count;
  }
  catch (...)
  {
    auto found = s_kept.find(&factory);
    if (found != s_kept.end() && found->second.empty())
    {
      s_kept.erase(found);
    }
    reown(factory, log, director->swig_get_self());
    throw;
  }
}

// Drops one count of log, and on the last the keep itself, re-owning the Log. Allocates nothing and cannot fail:
// destroy runs in a transport's delete, from close(), the at_exit hook and the GC's free.
static void release(FIX::LogFactory &factory, FIX::Log *log)
{
  auto found = s_kept.find(&factory);
  if (found == s_kept.end())
  {
    return;
  }
  auto kept = found->second.find(log);
  if (kept == found->second.end() || --kept->second.count > 0)
  {
    return;
  }
  VALUE object = kept->second.object;
  found->second.erase(kept);
  if (found->second.empty())
  {
    s_kept.erase(found);
  }
  reown(factory, log, object);
}

// Quickfix._logsKept(factory): how many Logs the binding keeps for factory, a LogFactory. For the tests.
VALUE logsKept(VALUE, VALUE factory)
{
  void *pointer = nullptr;
  if (!SWIG_IsOK(SWIG_ConvertPtr(factory, &pointer, SWIGTYPE_p_FIX__LogFactory, 0)) || !pointer)
  {
    rb_raise(rb_eTypeError, "Quickfix._logsKept takes a LogFactory");
  }
  auto found = s_kept.find(static_cast<const FIX::LogFactory *>(pointer));
  return SIZET2NUM(found == s_kept.end() ? 0 : found->second.size());
}
} // namespace QuickfixLogs

// The engine creates and destroys logs through the factory, so the factory
// adapter wraps each log it creates and unwraps it on the way back.
class RubyLogFactory : public FIX::LogFactory
{
public:
  static FIX::LogFactory &adapt(FIX::LogFactory &factory)
  {
    if (!dynamic_cast<Swig::Director *>(&factory))
    {
      return factory;
    }
    startSpawner();
    static std::map<FIX::LogFactory *, std::unique_ptr<RubyLogFactory>> adapters;
    std::unique_ptr<RubyLogFactory> &adapter = adapters[&factory];
    if (!adapter)
    {
      adapter.reset(new RubyLogFactory(factory));
    }
    return *adapter;
  }

  FIX::Log *create() override
  {
    FIX::Log *log = nullptr;
    withGvl([&]() { log = m_factory.create(); QuickfixLogs::keep(m_factory, log); });
    return wrap(log);
  }
  FIX::Log *create(const FIX::SessionID &sessionID) override
  {
    FIX::Log *log = nullptr;
    withGvl([&]() { log = m_factory.create(sessionID); QuickfixLogs::keep(m_factory, log); });
    return wrap(log);
  }
  void destroy(FIX::Log *log) override
  {
    RubyLog *adapter = dynamic_cast<RubyLog *>(log);
    FIX::Log *inner = adapter ? &adapter->log() : log;
    withGvl([&]() { m_factory.destroy(inner); QuickfixLogs::release(m_factory, inner); });
    delete adapter;
  }

private:
  explicit RubyLogFactory(FIX::LogFactory &factory) : m_factory(factory) {}

  static FIX::Log *wrap(FIX::Log *log)
  {
    return log && dynamic_cast<Swig::Director *>(log) ? new RubyLog(*log) : log;
  }

  FIX::LogFactory &m_factory;
};
%}

%rename(_getFieldName) FIX::DataDictionary::getFieldName;
%rename(_getValueName) FIX::DataDictionary::getValueName;
%rename(_getFieldTag) FIX::DataDictionary::getFieldTag;
%rename(_getGroup) FIX::DataDictionary::getGroup;

%typemap(in) std::string& (std::string temp) {
  temp = std::string((char*)StringValuePtr($input));
  $1 = &temp;
} 	 
	  	 
%typemap(argout) std::string& { 	 
  if( std::string("$1_type") == "std::string &" ) 	 
  { 	 
    rb_str_resize( $input, 0 );
    rb_str_append( $input, rb_str_new2($1->c_str()) );
  }
} 	 
	  	 
%typemap(in) int& (int temp) {
  temp = NUM2INT($input);
  $1 = &temp;
} 	 
	  	 
%typemap(argout) int& {
  if( std::string("$1_type") == "int &" )
  {
    vresult = result ? SWIG_From_int(static_cast< int >(*$1)) : Qnil;
  }
}

%typemap(in) FIX::DataDictionary const *& {
  // getGroup sets the pointer only when it finds the group (#121).
  $1 = new FIX::DataDictionary *[1];
  *$1 = 0;
}

%typemap(freearg) FIX::DataDictionary const *& {
  delete[] $1;
}

%typemap(argout) FIX::DataDictionary const *& {
  if( *$1 )
  {
    void* argp = 0;
    int res = SWIG_ConvertPtr($input, &argp, SWIGTYPE_p_FIX__DataDictionary, 0 );
    if( !SWIG_IsOK(res) || !argp )
      SWIG_exception_fail(SWIG_TypeError, "getGroup needs a DataDictionary to copy the group's dictionary into");
    *reinterpret_cast<FIX::DataDictionary *>(argp) = *(*$1);
  }
}

// A view holds its owner in an instance variable, which the GC marks, and a call whose result is its argument
// returns the argument's own object, so neither outlives what it points into (#194; ../quickfix.i). A wrapper's
// self is the receiver and argv the arguments after it. Message's getGroup returns a Group SWIG has not read yet.
%typemap(out, noblock=1) FIX::Header &getHeader, const FIX::Header &getHeader, FIX::Trailer &getTrailer,
                         const FIX::Trailer &getTrailer, const FIX::Dictionary &get {
  $result = SWIG_NewPointerObj(SWIG_as_voidptr($1), $descriptor, 0);
  quickfixOwnView($result, self);
}
// A group's view is also registered, so the calls that destroy its group can end it (#196, QuickfixViews below).
// This runs after the method's own redeliverKill, so it raises what lands while it registers the view.
%typemap(out, noblock=1) FIX::FieldMap &getGroupRef, FIX::FieldMap *getGroupPtr {
  $result = SWIG_NewPointerObj(SWIG_as_voidptr($1), $descriptor, 0);
  quickfixOwnView($result, self);
  if ($1)
  {
    bool registered = QuickfixViews::registerView($result, $1);
    redeliverKill();
    QuickfixViews::redeliverError();
    if (!registered)
      rb_memerror();
  }
}
// A callback's Message proxy owns nothing and points at the engine's own message, reused on the next
// parse (#199). Flag it into the running callback's frame, which ends it and the views taken from it
// when the callback returns. The pointer and own flag (0) match SWIG's default director proxy; only
// Application's four callbacks take a FIX::Message &, so only they are flagged.
%typemap(directorin, noblock=1) FIX::Message &, const FIX::Message & {
  $input = SWIG_NewPointerObj(SWIG_as_voidptr(&$1), $descriptor(FIX::Message *), 0);
  quickfixBeginCallbackProxy($input);
}
%{
// Ends a view: a proxy that owns nothing, of an object that is destroyed or about to be. Its pointer becomes null,
// and SWIG raises ObjectPreviouslyDeleted for it wherever it is passed afterwards, as self or as an argument of any
// kind. An owner is never ended: its pointer is what frees its object. SWIG gives a proxy that owns its object a
// free function, and every proxy it makes the @__swigtype__ variable.
bool quickfixEndView(VALUE view)
{
  if (TYPE(view) != T_DATA || RTYPEDDATA_P(view) || !RTEST(rb_ivar_defined(view, rb_intern("@__swigtype__"))) ||
      RDATA(view)->dfree)
    return false;
  DATA_PTR(view) = 0;
  return true;
}

// Quickfix._endView(view) ends view, and says whether it could: for the tests, and for quickfix_ruby.rb's
// TransportViews (#197).
VALUE quickfixTestEndView(VALUE, VALUE view) { return quickfixEndView(view) ? Qtrue : Qfalse; }
%}
// A method with overloads first asks each overload's typecheck whether it takes the arguments, and SWIG's took a
// proxy with a null pointer for an argument of no type, so the call raised ArgumentError ("Wrong arguments for
// overloaded method") where a method without overloads raises ObjectPreviouslyDeleted. The proxy is still of its
// class: these count it as one, and the overload chosen raises ObjectPreviouslyDeleted from its own conversion.
// SWIG's typemaps (typemaps/swigtype.swg), with that one test added; rvalue references take no proxy here.
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER, noblock=1) SWIGTYPE * {
  void *vptr = 0;
  int res = SWIG_ConvertPtr($input, &vptr, $descriptor, 0);
  $1 = SWIG_CheckState(res) || res == SWIG_ObjectPreviouslyDeletedError;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER, noblock=1) SWIGTYPE *const& {
  void *vptr = 0;
  int res = SWIG_ConvertPtr($input, &vptr, $*descriptor, 0);
  $1 = SWIG_CheckState(res) || res == SWIG_ObjectPreviouslyDeletedError;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER, noblock=1) SWIGTYPE &, const SWIGTYPE & {
  void *vptr = 0;
  int res = SWIG_ConvertPtr($input, &vptr, $descriptor, SWIG_POINTER_NO_NULL);
  $1 = SWIG_CheckState(res) || res == SWIG_ObjectPreviouslyDeletedError;
}
%typemap(typecheck, precedence=SWIG_TYPECHECK_POINTER, noblock=1) SWIGTYPE {
  void *vptr = 0;
  int res = SWIG_ConvertPtr($input, &vptr, $&descriptor, SWIG_POINTER_NO_NULL);
  $1 = SWIG_CheckState(res) || res == SWIG_ObjectPreviouslyDeletedError;
}

%typemap(out, noblock=1) FIX::FieldBase &getField { $result = argv[0]; }
%typemap(out, noblock=1) FIX::FieldMap &getGroup { $result = argv[2]; }
%typemap(out, noblock=1) FIX::Group &getGroup, Group &getGroup { $result = argv[1]; }

// A call that destroys a group a view may point at (#196; ../quickfix.i): QUICKFIX_RUBY_EXCEPTION, with BEFORE ahead
// of $action, which runs with the GVL. Session's send and sendToTarget release the GVL around $action alone, as
// QUICKFIX_RUBY_EXCEPTION_WITHOUT_GVL does, so BEFORE, and the destructor of anything it declares, run with it, and
// before tryRubyException translates a C++ exception. A skipped send is tried again as that wrapper tries any call
// (#228), after redelivering what BEFORE held; the next attempt runs BEFORE again.
%define QUICKFIX_VIEWS_EXCEPTION(decl, BEFORE)
%exception decl
{
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BEFORE
    $action
    return self;
  fail:
    return Qnil;
  }, caught) == Qnil)
  {
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
    }
    SWIG_fail;
  }
  redeliverKill();
  QuickfixViews::redeliverError();
}
%enddef
%define QUICKFIX_VIEWS_SESSION_EXCEPTION(decl, BEFORE)
%exception decl
{
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BEFORE
    return withoutGvl([&]() mutable -> VALUE
    {
      $action
      return self;
    });
  }, caught) == Qnil)
  {
    $cleanup
    if(caught.caught)
    {
      raiseCaught(caught);
    }
    redeliverKill();
    QuickfixViews::redeliverError();
    deliverSkippedInterrupt();
    return $wrapname(argc, argv, self);
  }
  redeliverKill();
  QuickfixViews::redeliverError();
}
%enddef

// Ruby's M:N thread scheduler (#277), which RUBY_MN_THREADS above zero turns on for the main Ractor from Ruby 3.3,
// runs Ruby threads on a shared pool of native threads: a Ruby thread switched out -- at the end of its timeslice, in
// a wait, or taking the GVL back after a call made without it -- may resume on another native thread, and another Ruby
// thread may then run on its own. The binding keeps each Ruby thread's state in C++ thread_locals, which belong to the
// native thread: the dispatch a worker's callback runs for, the callback's and GVL-free call's frames, the count
// close() refuses by, a held kill. Under M:N a worker switched out inside a callback left its dispatch, a frame on the
// waiting engine thread's stack, to the next Ruby thread on its native thread, whose binding call was handed to that
// frame after it had returned, and the process crashed within a second. So the binding refuses to load under M:N, as
// the VM reports it: " +MN" in RUBY_DESCRIPTION (version.c, from 3.3), its own decision, made once at boot. The
// refusal comes here, before ../quickfix.i defines any class and before the SIGINT reset further down, so a refused
// load leaves nothing of the binding behind. Ruby 3.4's rb_thread_lock_native_thread could instead keep each Ruby
// thread that enters the binding on a native thread of its own.
%{
#include <string_view>
namespace
{
bool mnThreadsOn()
{
  VALUE description = rb_const_get(rb_cObject, rb_intern("RUBY_DESCRIPTION"));
  return RB_TYPE_P(description, T_STRING) &&
         std::string_view(RSTRING_PTR(description), RSTRING_LEN(description)).find(" +MN") != std::string_view::npos;
}
}
%}
%init %{
  if (mnThreadsOn())
  {
    rb_raise(rb_eLoadError, "quickfix: the Ruby binding does not run under Ruby's M:N thread scheduler, which "
                            "RUBY_DESCRIPTION reports as +MN: unset RUBY_MN_THREADS. The binding keeps per-thread "
                            "state in C++, one copy per native thread, and M:N moves Ruby threads between them.");
  }
%}

%include ../quickfix.i

// #256, #263: a threaded initiator's first poll() connects each session on a thread of its own, and a threaded
// acceptor's block() starts its listeners and returns; either way engine threads run on, using the transport, until
// stop(). Such a transport was held only by the script's references, and once the script dropped it, the GC freed it
// under those threads. One left running so is pinned here: its Ruby object, in a Hash the GC marks, keyed by the
// FIX::Initiator * or FIX::Acceptor * that destroyTransport and the blocking registry test by. Once the call has run,
// poll()'s wrapper pins a threaded initiator it left running, and block()'s any transport it left running -- start()
// runs block() on a Ruby thread, so a started threaded acceptor is pinned too; stop()'s releases the pin once the
// transport is stopped, as does block()'s when it returns with it stopped (its interrupted thread is stopped by a
// thread of blockWithoutGvl's, not through stop()'s wrapper). Each reads isStopped() through the C++ pointer, not the
// wrapped method, which would let the GVL go, and changes the Hash before the GVL is let go again, so the steps never
// interleave: a stop() whose release lands after another thread has polled or blocked the transport again leaves it
// pinned, and a poll() or block() a stop() has already undone pins nothing -- as Python's #241 does under the GIL. A
// stop() made from a worker's callback runs on the engine thread waiting for that callback (#266). On one of the
// transport's own threads -- a connection thread stopping its own transport (#269) -- it cannot join that thread, which
// runs on, using the transport, once the stop() has returned (#255): so that stop() pins the transport rather than
// release it, and marks it, and block()'s wrapper leaves a marked transport pinned. Any other stop() that leaves the
// transport stopped has joined every thread, one an earlier stop() left included, and releases both, as Python's
// _quickfixUnpin does (#263). destroyTransport refuses a pinned transport; #close and the at_exit hook stop it first,
// which releases it. Nothing else is left running between calls: a reactor
// transport's poll() runs only in the call and its block() until it is stopped, a threaded initiator's block() runs
// until it is stopped too, and a threaded acceptor's poll() binds its listeners and starts no thread.
%{
namespace QuickfixRunning
{
// The pinned transports' address => Ruby object. A GC root, made in %init.
VALUE s_pinned = Qnil;

VALUE key(const void *transport) { return ULL2NUM(reinterpret_cast<uintptr_t>(transport)); }

bool isPinned(const void *transport)
{
  return transport && rb_hash_lookup2(s_pinned, key(transport), Qundef) != Qundef;
}

// After a poll() that ran: pins a threaded initiator it left running.
void pinIfRunning(VALUE self, FIX::Initiator *initiator)
{
  if (!initiator || initiator->isStopped() ||
      (!dynamic_cast<FIX::ThreadedSocketInitiator *>(initiator) &&
       !dynamic_cast<FIX::ThreadedSSLSocketInitiator *>(initiator)))
  {
    return;
  }
  rb_hash_aset(s_pinned, key(initiator), self);
}

// The transports a stop() made on one of their own threads left running there (#269), until a stop() made elsewhere,
// which joins that thread. Touched only with the GVL held, as s_pinned is.
std::set<const void *> s_leftByOwnStop;

// On the thread a stop() runs on, before the engine call: whether it is one of transport's own engine threads,
// running the stop() for a worker's callback (#266). A block() or poll() thread is one of the transport's own while
// the call lasts, but it serves no worker, and leaves the transport once the call returns, so it does not count.
bool isOwnThreadServingCall(const void *transport)
{
  return t_servingDispatch && FIX::TransportThread::isOwnedBy(transport);
}

// After a stop() that ran. One made on one of the transport's own threads could not join that thread, which runs on,
// using the transport (#255): it pins the transport, and marks it. Any other that leaves the transport stopped has
// joined every thread, one an earlier stop() left included (joinThreadsLeftByStop), and releases both.
template <class Transport> void afterStop(VALUE self, Transport *transport, bool ownStop)
{
  if (!transport)
  {
    return;
  }
  if (ownStop)
  {
    rb_hash_aset(s_pinned, key(transport), self);
    s_leftByOwnStop.insert(transport);
  }
  else if (transport->isStopped())
  {
    rb_hash_delete(s_pinned, key(transport));
    s_leftByOwnStop.erase(transport);
  }
}

// After a block() that ran: pins the transport if block() left it running -- a threaded acceptor's, which returns
// once its listeners are started (#263) -- and otherwise releases its pin once stopped, unless a stop() made on one of
// its own threads left that thread running (afterStop): a threaded initiator's block() returns as soon as that stop()
// has stopped it.
template <class Transport> void settleAfterBlock(VALUE self, Transport *transport)
{
  if (!transport)
  {
    return;
  }
  if (transport->isStopped())
  {
    if (!s_leftByOwnStop.count(transport))
    {
      rb_hash_delete(s_pinned, key(transport));
    }
  }
  else
  {
    rb_hash_aset(s_pinned, key(transport), self);
  }
}

// Quickfix._running(transport): whether it is pinned, for the tests.
VALUE isRunning(VALUE, VALUE object)
{
  void *pointer = 0;
  if (SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, SWIGTYPE_p_FIX__Initiator, 0)) && pointer)
  {
    return isPinned(pointer) ? Qtrue : Qfalse;
  }
  pointer = 0;
  return SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, SWIGTYPE_p_FIX__Acceptor, 0)) && pointer && isPinned(pointer)
             ? Qtrue
             : Qfalse;
}
} // namespace QuickfixRunning
%}

%{
#include <unordered_map>
#include <unordered_set>
// What quickfix_ruby.rb's TransportViews checks a session's view against (#197): the sessions of each transport
// made (TransportViews.constructed, through Quickfix._made) and not yet freed by the GC or deleted by
// destroyTransport; how many times sessions were freed; and what the deletes _destroyTransport is making will free,
// each address with the number of deletes that marked it (Quickfix._dying). Touched only with the GVL held: the GC's
// free function holds it, as the Ruby calls do.
namespace QuickfixOwned
{
std::unordered_set<const void *> s_made;
unsigned long long s_frees = 0;
std::unordered_map<const void *, unsigned long> s_dying;
// The marks of s_dying that this thread's deletes made, so that a delete's own callbacks, which run on its thread,
// tell them from another thread's (Quickfix._dyingElsewhere); and how many deletes destroyTransport has made on this
// thread, which _destroyTransport compares across its call (Quickfix._deletesMade). Thread-local, as
// QuickfixConstructions' are: a Ruby thread is one native thread here, as Init refuses M:N (#277).
thread_local std::unordered_map<const void *, unsigned long> t_dying;
thread_local unsigned long long t_deletes = 0;

// Before the GC's free function deletes transport (the unref in ../quickfix.i): its sessions are no longer made, and
// sessions were freed. Runs no Ruby code.
template <class Transport> void freeing(Transport *transport)
{
  if (!transport)
    return;
  ++s_frees;
  try
  {
    for (const void *session : QuickfixTransportViews::sessionsOf(*transport))
      s_made.erase(session);
  }
  catch (...)
  {
  }
}
} // namespace QuickfixOwned
%}

%{
// At exit Ruby frees every object in no particular order, so an initiator or acceptor freed after its store factory,
// log factory or application used them from its destructor (#105). quickfix_ruby.rb's at_exit hook, which runs while
// they are all alive, deletes each one through these instead, as #close does: the Ruby object gives up the pointer,
// so its finalizer does nothing, and any later call on it raises ObjectPreviouslyDeleted. One whose block() or poll()
// is still running is not touched, nor one pinned running (#256, #263). The delete goes through QuickfixPins, as the
// finalizer's does, so the factories and the application it was made with are let go once it has run (#201, #223).
//
// The delete runs without the GVL (#267), as stop() does. A reactor acceptor's destructor disconnects each session
// still logged on, and that session's onLogout, through a SynchronizedApplication, waits for the wrapper's mutex,
// which a threaded transport's connection thread holds while a worker runs its callback; the worker needs the GVL, so
// a delete holding it never returned, as the constructors did before #239. The destructor's callbacks take the GVL
// back through the adapters. Other threads run meanwhile, as during stop() and as in Python: the object has given up
// the pointer first, so a call on it raises, and what close() asks of a script -- not to race the transport's other
// calls on another thread -- covers the rest. QuickfixPins' entries are taken out with the delete and let go once the
// GVL is back. A callback that never returns still holds the delete, as it holds stop() (#240).
template <typename Transport> VALUE deleteWithoutGvl(Transport *transport, QuickfixCaught &caught)
{
  QuickfixPins::Taken taken;
  const VALUE result = tryRubyException(
      [&]() mutable
      {
        return withoutGvl(
            [&]() mutable -> VALUE
            {
              taken = QuickfixPins::take(transport);
              delete transport;
              return Qtrue;
            });
      },
      caught);
  QuickfixPins::letGo(taken);
  return result;
}

// Qtrue once deleted, Qfalse if refused, Qnil if not deleted after all: withoutGvl skipped the delete (#228), or
// something was thrown before it began (parked in caught). Either way nothing ran since the object gave up the
// pointer, so that is undone exactly -- SWIG 4.3.0's release changes DATA_PTR and dfree and nothing else -- and the
// object owns the transport again. A delete made is counted for this thread (QuickfixOwned::t_deletes) before this
// returns, and no instance variable is set on the object.
template <typename Transport> VALUE destroyTransport(VALUE object, swig_type_info *type, QuickfixCaught &caught)
{
  void *pointer = 0;
  if (!SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, type, 0)) || !pointer || isBlocking(pointer) ||
      QuickfixRunning::isPinned(pointer))
  {
    return Qfalse;
  }
  void *const ownedPointer = DATA_PTR(object);
  const RUBY_DATA_FUNC ownedFree = RDATA(object)->dfree;
  const auto restore = [&]()
  {
    DATA_PTR(object) = ownedPointer;
    RDATA(object)->dfree = ownedFree;
  };
  if (!SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, type, SWIG_POINTER_RELEASE)) || !pointer)
  {
    restore();
    return Qfalse;
  }
  // Its sessions are no longer made (QuickfixOwned) from before the delete, and are again if the delete was skipped.
  // The vector is gone before anything below can raise.
  {
    QuickfixTransportViews::Addresses sessions;
    try
    {
      sessions = QuickfixTransportViews::sessionsOf(*static_cast<Transport *>(pointer));
    }
    catch (...)
    {
    }
    for (const void *session : sessions)
      QuickfixOwned::s_made.erase(session);
    if (deleteWithoutGvl(static_cast<Transport *>(pointer), caught) == Qnil)
    {
      restore();
      try
      {
        QuickfixOwned::s_made.insert(sessions.begin(), sessions.end());
      }
      catch (...)
      {
      }
      return Qnil;
    }
  }
  ++QuickfixOwned::t_deletes;
  return Qtrue;
}

// A delete not made is tried again once the interrupt is delivered, as a wrapper's call is (#228), from the top: what
// runs meanwhile may have closed the transport or set it running. A raise there leaves the transport undeleted and
// owned by its object, as any call a raise ends. No object with a destructor lives in these frames across a raise.
// A delete made is counted for its thread (QuickfixOwned::t_deletes) before these return. Another thread's Thread#raise
// or Thread#kill can arrive while the delete runs without the GVL, and Ruby delivers it as the C method returns, before
// its caller sees the result; _destroyTransport ends the views made meanwhile in an ensure, reading the count. Unlike a
// wrapper, these deliver no Thread#kill held from a callback (#147): one that lands in the destructor's goes on at the
// thread's next wrapped call, as it did when the delete held the GVL.
VALUE destroyInitiator(VALUE self, VALUE object)
{
  QuickfixCaught caught;
  const VALUE result = destroyTransport<FIX::Initiator>(object, SWIGTYPE_p_FIX__Initiator, caught);
  if (result == Qnil)
  {
    raiseCaught(caught);
    deliverSkippedInterrupt();
    return destroyInitiator(self, object);
  }
  return result;
}

VALUE destroyAcceptor(VALUE self, VALUE object)
{
  QuickfixCaught caught;
  const VALUE result = destroyTransport<FIX::Acceptor>(object, SWIGTYPE_p_FIX__Acceptor, caught);
  if (result == Qnil)
  {
    raiseCaught(caught);
    deliverSkippedInterrupt();
    return destroyAcceptor(self, object);
  }
  return result;
}
%}

%{
#include <unordered_map>
#include <unordered_set>
namespace QuickfixViews
{
// The group views handed out (#196; ../quickfix.i). An ObjectSpace::WeakMap holds each view, as the value of a number
// of its own, which no other entry shares and Ruby never collects, so a view still goes when Ruby collects it: Ruby's
// C API has no weak reference of its own. A view's address is its pointer until it is ended. The counts, by address,
// serve the fast check and say when the map needs walking: they never miss a view that has not been ended, and may
// count views collected since the last walk recounted them. A walk ends the views of the
// groups a call destroys by nulling their pointers (quickfixEndView), and SWIG raises ObjectPreviouslyDeleted for
// them from then on.
//
// An ended view stays in the map until Ruby collects it, so a loop that ends a view on every pass would walk every
// view it had made since the last GC. Instead, once the map holds more than twice the views not ended, and 16 more,
// a walk keeps the views it finds not ended, and a new map of those replaces it (WeakMap#delete is Ruby 3.3's). So a
// walk costs O(views not ended), amortized.
//
// Each call into Ruby here may switch threads, or run a trap handler or a finalizer that registers views itself,
// and may deliver a Thread#raise, a Thread#kill or a throw. Each lands after the call has done its work: each_pair's
// block calls nothing that checks for one. So nothing here holds an iterator or a count across such a call, a walk
// is repeated when a view was registered while it ran, a map is replaced only if none was, and what lands is held
// for the method's wrapper to deliver once it is out of C++ frames: a kill by deferKill, anything else by protect
// (redeliverError). While one is held, nothing here calls into Ruby again, where a second could land over it.
static VALUE s_map = Qnil;
// The number the last view was kept under, here or in quickfix_ruby.rb's TransportViews (nextNumber).
static unsigned long long s_numbered = 0;
static std::unordered_map<const void *, size_t> s_counts;
static size_t s_total = 0;
// The map's entries as the last walk found them, and the views registered since: more than it holds once Ruby has
// collected some.
static size_t s_entries = 0;
static size_t s_registrations = 0;
static size_t s_idle = 0;
static size_t s_lastGc = 0;
static size_t s_walkAt = 64;
// How many times something landed in protect: for the tests, which show they reach it.
static size_t s_landed = 0;
// What protect caught, for redeliverError: its tag, and $! as protect found it, compared, not kept, since Ruby
// keeps it there.
thread_local int t_heldTag = 0;
thread_local VALUE t_heldError = Qnil;

static bool holding() { return t_heldTag || t_deferredKill; }

// Calls into Ruby, unless something is held already, so that nothing it raises or throws unwinds through C++
// frames. A kill is held by deferKill; anything else by its tag, to go on with rb_jump_tag as it would have gone on.
// False if it did not call, or something landed. call creates no C++ object that needs destroying.
template <typename Call> static bool protect(Call &call)
{
  if (holding())
    return false;
  int state = 0;
  rb_protect(
      [](VALUE call) -> VALUE
      {
        (*reinterpret_cast<Call *>(call))();
        return Qnil;
      },
      reinterpret_cast<VALUE>(&call), &state);
  if (!state)
    return true;
  ++s_landed;
  if (!deferKill(rb_errinfo()))
  {
    t_heldTag = state;
    t_heldError = rb_errinfo();
  }
  return false;
}

// With the GVL, where a longjmp leaves no C++ frame that needs unwinding: after redeliverKill, which outranks it.
// What protect held goes on as it would have; if $! no longer holds it, it was lost, and that is raised instead.
void redeliverError()
{
  if (!t_heldTag)
    return;
  int tag = t_heldTag;
  VALUE error = t_heldError;
  t_heldTag = 0;
  t_heldError = Qnil;
  if (rb_errinfo() != error)
    rb_raise(rb_eThreadError, "quickfix: what landed while views were registered or ended was lost before it could "
                              "be delivered");
  rb_jump_tag(tag);
}

// A number no view has been kept under, as an Integer: a Fixnum, which allocates nothing.
static VALUE nextNumber() { return ULL2NUM(++s_numbered); }

struct Walk
{
  const std::unordered_set<const void *> *doomed;
  // The views not ended, each after its number, when the map is to be replaced: an array made with room for
  // as many as the counts allow, so that pushing never allocates; Qnil if not, or if they did not fit.
  VALUE kept;
  long room;
  std::unordered_map<const void *, size_t> counts;
  size_t total = 0;
  size_t entries = 0;
  bool failed = false;
  bool refused = false;
};

// Calls nothing that can raise, allocate or let other Ruby code run, so a walk is never cut short once it has begun.
static VALUE walkView(RB_BLOCK_CALL_FUNC_ARGLIST(number, data))
{
  Walk *walk = reinterpret_cast<Walk *>(data);
  ++walk->entries;
  const VALUE view = argv[1];
  const void *address = DATA_PTR(view);
  if (!address)
    return Qnil;
  if (walk->doomed && walk->doomed->count(address))
  {
    if (quickfixEndView(view))
      return Qnil;
    walk->refused = true;
  }
  try
  {
    ++walk->counts[address];
    ++walk->total;
  }
  catch (...)
  {
    walk->failed = true;
  }
  if (!NIL_P(walk->kept))
  {
    if (walk->room >= 2)
    {
      rb_ary_push(walk->kept, argv[0]);
      rb_ary_push(walk->kept, view);
      walk->room -= 2;
    }
    else
    {
      walk->kept = Qnil;
    }
  }
  return Qnil;
}

// A new map of the views kept replaces the old one, if every one went in and no view was registered meanwhile: one
// registered meanwhile is in the old map alone.
static void replace(VALUE kept)
{
  size_t registrations = s_registrations;
  VALUE map = Qnil;
  auto make = [&]() { map = rb_class_new_instance(0, nullptr, rb_path2class("ObjectSpace::WeakMap")); };
  if (!protect(make))
    return;
  for (long i = 0; i + 1 < RARRAY_LEN(kept); i += 2)
  {
    VALUE number = RARRAY_AREF(kept, i);
    VALUE view = RARRAY_AREF(kept, i + 1);
    auto store = [&]() { rb_funcall(map, rb_intern("[]="), 2, number, view); };
    if (!protect(store))
      return;
  }
  if (registrations != s_registrations)
    return;
  s_map = map;
  s_entries = static_cast<size_t>(RARRAY_LEN(kept) / 2);
  RB_GC_GUARD(map);
}

// Walks the map: ends the views at doomed, if given, recounts the rest, and replaces the map if ended views fill
// it. Repeated when a view was registered while it ran, which the recount may miss; ending a view twice is
// harmless. False if it never ran undisturbed, if something landed, or if a view at doomed could not be ended:
// quickfixEndView refuses one that owns its object, which no view does.
static bool walk(const std::unordered_set<const void *> *doomed)
{
  VALUE kept = Qnil;
  long room = 0;
  if (s_entries > 2 * s_total + 16)
  {
    room = static_cast<long>(2 * s_total);
    auto make = [&]() { kept = rb_ary_new_capa(room); };
    if (!protect(make))
      return false;
  }
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    size_t registrations = s_registrations;
    Walk pass{doomed, attempt ? Qnil : kept, room};
    auto each = [&]()
    { rb_block_call(s_map, rb_intern("each_pair"), 0, nullptr, walkView, reinterpret_cast<VALUE>(&pass)); };
    if (!protect(each))
      return false;
    if (registrations != s_registrations)
      continue;
    if (!pass.failed)
    {
      s_counts.swap(pass.counts);
      s_total = pass.total;
    }
    s_entries = pass.entries;
    s_lastGc = rb_gc_count();
    s_idle = 0;
    if (!NIL_P(pass.kept))
      replace(pass.kept);
    RB_GC_GUARD(kept);
    return !pass.refused;
  }
  return false;
}

// From a wrapper's out typemap, which delivers what landed here, so a view that may be missing from the map is
// never handed out. It is counted first, so a count never misses it. False if it is not in the map.
bool registerView(VALUE view, const void *address)
{
  try
  {
    ++s_counts[address];
  }
  catch (...)
  {
    return false;
  }
  ++s_total;
  ++s_entries;
  ++s_registrations;
  auto store = [&]() { rb_funcall(s_map, rb_intern("[]="), 2, nextNumber(), view); };
  if (!protect(store))
    return false;
  if (s_total >= s_walkAt)
  {
    if (rb_gc_count() != s_lastGc)
      walk(nullptr);
    s_walkAt = std::max<size_t>(64, 2 * s_total);
  }
  return true;
}

bool anyGroupViews() { return s_total != 0; }

// A call that destroys groups with views runs only once those views are ended. Calls that end nothing recount the
// map once they outnumber its views, if a GC may have collected some.
void endViews(const Addresses &addresses)
{
  if (!s_total)
    return;
  std::unordered_set<const void *> doomed;
  for (const void *address : addresses)
    if (s_counts.count(address))
      doomed.insert(address);
  if (doomed.empty())
  {
    if (++s_idle >= s_total && rb_gc_count() != s_lastGc)
      walk(nullptr);
    return;
  }
  if (!walk(&doomed))
    throw FIX::RuntimeError("the views of the groups this call destroys could not be ended");
}
}

// For the tests: Quickfix._viewCount is how many group views are registered and not ended, after a recount;
// Quickfix._viewEntries how many entries the registry's map holds, ended views among them; and Quickfix._viewsLanded
// how many times something landed in the registry's own calls into Ruby.
VALUE quickfixTestViewCount(VALUE)
{
  QuickfixViews::walk(nullptr);
  redeliverKill();
  QuickfixViews::redeliverError();
  return SIZET2NUM(QuickfixViews::s_total);
}

VALUE quickfixTestViewEntries(VALUE) { return rb_funcall(QuickfixViews::s_map, rb_intern("size"), 0); }

// Quickfix._viewKeys, for the tests: the keys of the registry's map, the views of ended groups' among them.
VALUE quickfixTestViewKeys(VALUE) { return rb_funcall(QuickfixViews::s_map, rb_intern("keys"), 0); }

VALUE quickfixTestViewsLanded(VALUE) { return SIZET2NUM(QuickfixViews::s_landed); }

// For quickfix_ruby.rb, which keeps the views of transports (#197; ../quickfix.i): addresses, as Integers. Nothing
// here calls into Ruby while a C++ object that needs destroying is alive, except on running out of memory.
namespace QuickfixTransportViews
{
static VALUE toRuby(const Addresses &addresses)
{
  VALUE result = rb_ary_new_capa(static_cast<long>(addresses.size()));
  for (const void *address : addresses)
    rb_ary_push(result, ULL2NUM(reinterpret_cast<uintptr_t>(address)));
  return result;
}

// What get finds in transport, an Initiator or an Acceptor: nothing in anything else, or in one never made or
// already destroyed.
template <typename Get> static VALUE ofTransport(VALUE transport, Get get)
{
  Addresses addresses;
  bool failed = false;
  try
  {
    void *pointer = 0;
    if (SWIG_IsOK(SWIG_ConvertPtr(transport, &pointer, SWIGTYPE_p_FIX__Initiator, 0)) && pointer)
      addresses = get(*static_cast<FIX::Initiator *>(pointer));
    else if (SWIG_IsOK(SWIG_ConvertPtr(transport, &pointer, SWIGTYPE_p_FIX__Acceptor, 0)) && pointer)
      addresses = get(*static_cast<FIX::Acceptor *>(pointer));
  }
  catch (...)
  {
    failed = true;
  }
  if (failed)
    rb_memerror();
  return toRuby(addresses);
}
}

// Quickfix._transportAddresses(transport): what its destructor frees that a view can point at.
VALUE quickfixTransportAddresses(VALUE, VALUE transport)
{
  return QuickfixTransportViews::ofTransport(transport, [](auto &t) { return QuickfixTransportViews::addressesOf(t); });
}

// Quickfix._sessionAddresses(transport): the sessions it made.
VALUE quickfixSessionAddresses(VALUE, VALUE transport)
{
  return QuickfixTransportViews::ofTransport(transport, [](auto &t) { return QuickfixTransportViews::sessionsOf(t); });
}

static const void *sessionAt(VALUE address)
{
  return reinterpret_cast<const void *>(static_cast<uintptr_t>(NUM2ULL(address)));
}

// Quickfix._made(addresses): the sessions at addresses, Integers as _sessionAddresses gives them, are made
// (QuickfixOwned), for TransportViews.constructed.
VALUE quickfixMade(VALUE, VALUE addresses)
{
  Check_Type(addresses, T_ARRAY);
  for (long i = 0; i < RARRAY_LEN(addresses); ++i)
  {
    const void *session = sessionAt(RARRAY_AREF(addresses, i));
    bool failed = false;
    try
    {
      QuickfixOwned::s_made.insert(session);
    }
    catch (...)
    {
      failed = true;
    }
    if (failed)
      rb_memerror();
  }
  return Qnil;
}

// Quickfix._madeSession(address): whether the session at address is made (QuickfixOwned).
VALUE quickfixMadeSession(VALUE, VALUE address) { return QuickfixOwned::s_made.count(sessionAt(address)) ? Qtrue : Qfalse; }

// Quickfix._frees: how many times sessions were freed (QuickfixOwned), and Quickfix._sessionsFreed counts one more,
// for TransportViews.
VALUE quickfixFrees(VALUE) { return ULL2NUM(QuickfixOwned::s_frees); }

VALUE quickfixSessionsFreed(VALUE)
{
  ++QuickfixOwned::s_frees;
  return Qnil;
}

// Ends one mark of each of the first count addresses, which are all Integers, for every thread
// (QuickfixOwned::s_dying) and for this one (t_dying). Never allocates, so never throws.
static void endDying(VALUE addresses, long count)
{
  for (long i = 0; i < count; ++i)
  {
    const void *session = sessionAt(RARRAY_AREF(addresses, i));
    for (auto *marks : {&QuickfixOwned::s_dying, &QuickfixOwned::t_dying})
    {
      const auto found = marks->find(session);
      if (found != marks->end() && --found->second == 0)
        marks->erase(found);
    }
  }
}

// Each of addresses as an address, raising before anything is marked or unmarked if one is not.
static void checkAddresses(VALUE addresses)
{
  Check_Type(addresses, T_ARRAY);
  for (long i = 0; i < RARRAY_LEN(addresses); ++i)
    sessionAt(RARRAY_AREF(addresses, i));
}

// A cell: a one-element Array that what starts something fills and what ends it empties (Quickfix._dying,
// Quickfix._constructionStarted), so that a start or an end called again does nothing. Checked before anything is
// counted, so that filling or emptying it cannot fail after.
static void checkCell(VALUE cell)
{
  Check_Type(cell, T_ARRAY);
  rb_check_frozen(cell);
  if (RARRAY_LEN(cell) != 1)
    rb_raise(rb_eArgError, "quickfix: a cell is an Array of one element");
}

// Quickfix._dying(addresses, cell): what is at addresses, Integers as _transportAddresses gives them, is what a delete
// _destroyTransport is making will free, until Quickfix._dyingOver(addresses, cell); each address is marked once more
// (QuickfixOwned), for this thread too, and cell is filled. All or none: running out of memory raises NoMemoryError
// with nothing marked and cell empty. With cell filled already, marks nothing. Returns true.
VALUE quickfixDying(VALUE, VALUE addresses, VALUE cell)
{
  checkAddresses(addresses);
  checkCell(cell);
  if (RTEST(RARRAY_AREF(cell, 0)))
    return Qtrue;
  const long count = RARRAY_LEN(addresses);
  long marked = 0;
  bool failed = false;
  try
  {
    for (; marked < count; ++marked)
    {
      // Both entries first, since either may throw; one left new at 0 reads as no mark.
      const void *session = sessionAt(RARRAY_AREF(addresses, marked));
      unsigned long &all = QuickfixOwned::s_dying[session];
      unsigned long &here = QuickfixOwned::t_dying[session];
      ++all;
      ++here;
    }
  }
  catch (...)
  {
    failed = true;
  }
  if (failed)
  {
    endDying(addresses, marked);
    rb_memerror();
  }
  RARRAY_ASET(cell, 0, Qtrue);
  return Qtrue;
}

// Quickfix._dyingOver(addresses, cell): ends the marks Quickfix._dying(addresses, cell) made, and empties cell. With
// cell empty, ends nothing.
VALUE quickfixDyingOver(VALUE, VALUE addresses, VALUE cell)
{
  checkAddresses(addresses);
  checkCell(cell);
  if (!RTEST(RARRAY_AREF(cell, 0)))
    return Qnil;
  endDying(addresses, RARRAY_LEN(addresses));
  RARRAY_ASET(cell, 0, Qnil);
  return Qnil;
}

// Quickfix._dyingAt(address): how many of the deletes being made marked address (Quickfix._dying), 0 if none.
VALUE quickfixDyingAt(VALUE, VALUE address)
{
  const auto found = QuickfixOwned::s_dying.find(sessionAt(address));
  return ULONG2NUM(found == QuickfixOwned::s_dying.end() ? 0 : found->second);
}

// Quickfix._dyingElsewhere(address): how many of the deletes being made on other threads marked address: all of its
// marks (Quickfix._dying) but this thread's. Signed, so that a mark of this thread's left behind shows.
VALUE quickfixDyingElsewhere(VALUE, VALUE address)
{
  const void *session = sessionAt(address);
  const auto all = QuickfixOwned::s_dying.find(session);
  const auto here = QuickfixOwned::t_dying.find(session);
  return LL2NUM(static_cast<long long>(all == QuickfixOwned::s_dying.end() ? 0 : all->second) -
                static_cast<long long>(here == QuickfixOwned::t_dying.end() ? 0 : here->second));
}

// Quickfix._deletesMade: how many deletes destroyTransport has made on this thread.
VALUE quickfixDeletesMade(VALUE) { return ULL2NUM(QuickfixOwned::t_deletes); }

// Quickfix._released(transport): whether close() and the exit hook have nothing left to do for transport, an Initiator
// or an Acceptor. It has given its C++ object up to a delete (destroyTransport): SWIG's release clears both its pointer
// and its free function, and only a skipped delete's restore puts them back; a transport whose constructor is running,
// or raised, has no pointer yet but still its free function. Or it is the program's, and this process was forked from
// it (#337). A TypeError for anything else.
VALUE quickfixReleased(VALUE, VALUE transport)
{
  bool isTransport = false;
  for (swig_type_info *type : {SWIGTYPE_p_FIX__Initiator, SWIGTYPE_p_FIX__Acceptor})
  {
    if (type->clientdata && RTEST(rb_obj_is_kind_of(transport, static_cast<swig_class *>(type->clientdata)->klass)))
      isTransport = true;
  }
  if (!isTransport || TYPE(transport) != T_DATA || RTYPEDDATA_P(transport))
    rb_raise(rb_eTypeError, "Quickfix._released takes an Initiator or an Acceptor");
  if (!DATA_PTR(transport))
    return RDATA(transport)->dfree ? Qfalse : Qtrue;
  for (swig_type_info *type : {SWIGTYPE_p_FIX__Initiator, SWIGTYPE_p_FIX__Acceptor})
  {
    void *pointer = nullptr;
    if (SWIG_IsOK(SWIG_ConvertPtr(transport, &pointer, type, 0)) && QuickfixPins::inherited(pointer))
      return Qtrue;
  }
  return Qfalse;
}

// Quickfix._constructionStarted(cell): a transport's constructor is about to run on this thread (KeepsArguments). Fills
// cell (checkCell) with the mark Quickfix._constructionEnded(cell) takes once it is over. With cell filled already,
// counts nothing. Never allocates: the mark is a Fixnum.
VALUE quickfixConstructionStarted(VALUE, VALUE cell)
{
  checkCell(cell);
  if (!NIL_P(RARRAY_AREF(cell, 0)))
    return Qnil;
  const VALUE mark = ULONG2NUM(QuickfixConstructions::t_told.size());
  ++QuickfixConstructions::s_running;
  ++QuickfixConstructions::t_running;
  RARRAY_ASET(cell, 0, mark);
  return Qnil;
}

// Quickfix._constructionEnded(cell): the constructor that Quickfix._constructionStarted(cell) counted is over however
// it went, and what onCreate was told of since is forgotten; cell is emptied. With cell empty, ends nothing. Never
// allocates.
VALUE quickfixConstructionEnded(VALUE, VALUE cell)
{
  checkCell(cell);
  const VALUE mark = RARRAY_AREF(cell, 0);
  if (NIL_P(mark))
    return Qnil;
  const unsigned long told = NUM2ULONG(mark);
  if (told < QuickfixConstructions::t_told.size())
  {
    QuickfixConstructions::t_told.resize(told);
  }
  if (QuickfixConstructions::t_running > 0)
  {
    --QuickfixConstructions::t_running;
  }
  if (QuickfixConstructions::s_running > 0)
  {
    --QuickfixConstructions::s_running;
  }
  RARRAY_ASET(cell, 0, Qnil);
  return Qnil;
}

namespace
{
// The most runs Quickfix._toItsEnd gives a block: one that raised this many times in a row is not going to end.
const unsigned toItsEndRuns = 100;

VALUE yieldToBlock(VALUE) { return rb_yield(Qnil); }
} // namespace

// Quickfix._toItsEnd { ... }: runs the block to its end, again from its start each time it raises, and then raises the
// first exception it raised; after toItsEndRuns runs that each raised, raises that. So a trap proc that raises in it,
// which no mask defers, cannot leave it half done (GHSA-pj86-5g8j-376h). Any other jump out of it, a throw or a kill,
// goes on at once. Between runs no Ruby runs, and $! is cleared, as Ruby asks of an rb_protect caller that goes on.
// Its blocks (quickfix_ruby.rb's _uninterrupted) can each be run again from its start. Nothing here needs unwinding:
// the frame holds no C++ object.
VALUE quickfixToItsEnd(VALUE)
{
  rb_need_block();
  VALUE first = Qnil;
  for (unsigned run = 1;; ++run)
  {
    int state = 0;
    const VALUE result = rb_protect(yieldToBlock, Qnil, &state);
    if (state == 0)
    {
      if (!NIL_P(first))
        rb_exc_raise(first);
      return result;
    }
    if (state != raiseTag)
      rb_jump_tag(state);
    if (NIL_P(first))
      first = rb_errinfo();
    rb_set_errinfo(Qnil);
    if (run == toItsEndRuns)
      rb_exc_raise(first);
  }
}

// Quickfix._constructingElsewhere(address): whether a transport's constructor is running, on any thread, and the
// session at address is not one that onCreate was told of on this thread while one of its own runs.
VALUE quickfixConstructingElsewhere(VALUE, VALUE address)
{
  if (QuickfixConstructions::s_running == 0)
  {
    return Qfalse;
  }
  const void *session = sessionAt(address);
  for (const void *told : QuickfixConstructions::t_told)
  {
    if (told == session)
    {
      return Qfalse;
    }
  }
  return Qtrue;
}

// Quickfix._constructions: [the transport constructors running on every thread, those on this one, the sessions
// onCreate was told of on this one while they run].
VALUE quickfixConstructions(VALUE)
{
  return rb_ary_new_from_args(3, ULONG2NUM(QuickfixConstructions::s_running),
                              ULONG2NUM(QuickfixConstructions::t_running),
                              ULONG2NUM(QuickfixConstructions::t_told.size()));
}

// Quickfix._liveSessions: the sessions that exist.
VALUE quickfixLiveSessions(VALUE)
{
  QuickfixTransportViews::Addresses live;
  bool failed = false;
  try
  {
    live = QuickfixTransportViews::liveSessions();
  }
  catch (...)
  {
    failed = true;
  }
  if (failed)
    rb_memerror();
  return QuickfixTransportViews::toRuby(live);
}

// Quickfix._viewNumber: a number no view has been kept under, for quickfix_ruby.rb's TransportViews, whose maps keep
// each view under one, as QuickfixViews' does.
VALUE quickfixViewNumber(VALUE) { return QuickfixViews::nextNumber(); }

// Quickfix._viewAddress(view): what view points at, if it is a view -- a proxy that owns nothing and is not ended,
// as quickfixEndView would take -- and nil if not.
VALUE quickfixViewAddress(VALUE, VALUE view)
{
  if (TYPE(view) != T_DATA || RTYPEDDATA_P(view) || !RTEST(rb_ivar_defined(view, rb_intern("@__swigtype__"))) ||
      RDATA(view)->dfree || !DATA_PTR(view))
    return Qnil;
  return ULL2NUM(reinterpret_cast<uintptr_t>(DATA_PTR(view)));
}
%}
	  	 
// For the tests (ExceptionTestCase.rb): Quickfix._throw(kind) throws the kind-th of the exceptions tryRubyException
// has a handler for (../quickfix.i), in the order of its handlers, then a std::exception and then an int; and
// Quickfix._currentException is std::current_exception() != nullptr, from outside any handler.
%rename(_throw) quickfixTestThrow;
%rename(_currentException) quickfixTestCurrentException;
%inline %{
void quickfixTestThrow(int kind)
{
  switch (kind)
  {
  case 0:
    throw FIX::DataDictionaryNotFound("FIX.9.9");
  case 1:
    throw FIX::FieldNotFound(44);
  case 2:
    throw FIX::FieldConvertError();
  case 3:
    throw FIX::MessageParseError();
  case 4:
    throw FIX::InvalidMessage();
  case 5:
    throw FIX::ConfigError();
  case 6:
    throw FIX::RuntimeError();
  case 7:
    throw FIX::InvalidTagNumber();
  case 8:
    throw FIX::RequiredTagMissing();
  case 9:
    throw FIX::TagNotDefinedForMessage();
  case 10:
    throw FIX::NoTagValue();
  case 11:
    throw FIX::IncorrectTagValue();
  case 12:
    throw FIX::IncorrectDataFormat();
  case 13:
    throw FIX::IncorrectMessageStructure();
  case 14:
    throw FIX::DuplicateFieldNumber();
  case 15:
    throw FIX::InvalidMessageType();
  case 16:
    throw FIX::UnsupportedMessageType();
  case 17:
    throw FIX::UnsupportedVersion();
  case 18:
    throw FIX::TagOutOfOrder();
  case 19:
    throw FIX::RepeatedTag();
  case 20:
    throw FIX::RepeatingGroupCountMismatch();
  case 21:
    throw FIX::DoNotSend();
  case 22:
    throw FIX::RejectLogon();
  case 23:
    throw FIX::SessionNotFound();
  case 24:
    throw FIX::IOException();
  case 25:
    throw FIX::SocketSendFailed("send");
  case 26:
    throw FIX::SocketRecvFailed("receive");
  case 27:
    throw FIX::SocketCloseFailed("close");
  case 28:
    throw FIX::SocketException("socket");
  case 29:
    throw FIX::Exception("Exception", "the base class");
  case 30:
    throw std::runtime_error("a std::exception");
  case 31:
    throw 31;
  }
}

bool quickfixTestCurrentException() { return static_cast<bool>(std::current_exception()); }
%}

// Without director:except a Log or LogFactory method calls Ruby with a bare
// rb_funcall, and an exception longjmps out through the engine's C++ frames (#112).
%define QUICKFIX_RUBY_EXIT_ON_ERROR(method)
%feature("director:except") method {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    exitOnCallbackError( $error );
  }
}
%enddef

// create has a Log to return and none to make, so a kill there still ends the
// process.
%feature("director:except") FIX::LogFactory::create {
  if( $error != 0 ) {
    exitOnCallbackError( $error );
  }
}

QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::Log::clear)
QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::Log::backup)
QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::Log::onIncoming)
QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::Log::onOutgoing)
QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::Log::onEvent)
QUICKFIX_RUBY_EXIT_ON_ERROR(FIX::LogFactory::destroy)

%feature("director:except") FIX::Application::onCreate {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    exitOnCallbackError( $error );
  }
}

%feature("director:except") FIX::Application::onLogon {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    exitOnCallbackError( $error );
  }
}

%feature("director:except") FIX::Application::onLogout {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    exitOnCallbackError( $error );
  }
}

%feature("director:except") FIX::Application::toAdmin {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    exitOnCallbackError( $error );
  }
}

%feature("director:except") FIX::Application::toApp {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    void* result;

    if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__DoNotSend, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::DoNotSend*)result);
    } else {
      exitOnCallbackError( $error );
    }
  }
}

%feature("director:except") FIX::Application::fromAdmin {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    void* result;

    if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__FieldNotFound, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::FieldNotFound*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__IncorrectDataFormat, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::IncorrectDataFormat*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__IncorrectTagValue, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::IncorrectTagValue*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__RejectLogon, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::RejectLogon*)result);
    } else {
      exitOnCallbackError( $error );
    }
  }
}

%feature("director:except") FIX::Application::fromApp {
  if( $error != 0 ) {
    if( deferKill( $error ) ) return Qnil;
    void* result;

    if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__FieldNotFound, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::FieldNotFound*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__IncorrectDataFormat, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::IncorrectDataFormat*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__IncorrectTagValue, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::IncorrectTagValue*)result);
    } else if( SWIG_ConvertPtr($error, &result, SWIGTYPE_p_FIX__UnsupportedMessageType, 0 ) != -1 ) {
      rb_set_errinfo(Qnil);
      throw *((FIX::UnsupportedMessageType*)result);
    } else {
      exitOnCallbackError( $error );
    }
  }
}

%init %{
#ifndef _MSC_VER
      struct sigaction new_action, old_action;
      new_action.sa_handler = SIG_DFL;
      sigemptyset( &new_action.sa_mask );
      new_action.sa_flags = 0;
      sigaction( SIGINT, &new_action, &old_action );
#endif
%}

%init %{
  // Interned once, so a callback frame's destructor -- which ends a kept proxy's views after the
  // director's obj0 is gone -- reads them without ever allocating an id (#199).
  quickfixCallbackRootId = rb_intern("@quickfixCallbackRoot");
  quickfixCallbackViewsId = rb_intern("@quickfixCallbackViews");
  rb_define_module_function(mQuickfix, "_destroyInitiator", RUBY_METHOD_FUNC(destroyInitiator), 1);
  rb_define_module_function(mQuickfix, "_destroyAcceptor", RUBY_METHOD_FUNC(destroyAcceptor), 1);
  rb_define_module_function(mQuickfix, "_initiatorBlocking", RUBY_METHOD_FUNC(isInitiatorBlocking), 1);
  rb_define_module_function(mQuickfix, "_acceptorBlocking", RUBY_METHOD_FUNC(isAcceptorBlocking), 1);
  rb_define_module_function(mQuickfix, "_running", RUBY_METHOD_FUNC(QuickfixRunning::isRunning), 1);
  // The pinned transports (QuickfixRunning): a root before it exists, so no GC can take it in between.
  rb_gc_register_address(&QuickfixRunning::s_pinned);
  QuickfixRunning::s_pinned = rb_hash_new();
  rb_define_module_function(mQuickfix, "_onSpawnerThread", RUBY_METHOD_FUNC(onSpawnerThread), 0);
  rb_define_module_function(mQuickfix, "_forceNextSpawnFailure", RUBY_METHOD_FUNC(forceNextSpawnFailure), -1);
  rb_define_module_function(mQuickfix, "_inCallback", RUBY_METHOD_FUNC(inCallback), 0);
  rb_define_module_function(mQuickfix, "_endView", RUBY_METHOD_FUNC(quickfixTestEndView), 1);
  rb_define_module_function(mQuickfix, "_viewCount", RUBY_METHOD_FUNC(quickfixTestViewCount), 0);
  rb_define_module_function(mQuickfix, "_viewEntries", RUBY_METHOD_FUNC(quickfixTestViewEntries), 0);
  rb_define_module_function(mQuickfix, "_viewKeys", RUBY_METHOD_FUNC(quickfixTestViewKeys), 0);
  rb_define_module_function(mQuickfix, "_viewsLanded", RUBY_METHOD_FUNC(quickfixTestViewsLanded), 0);
  rb_define_module_function(mQuickfix, "_transportAddresses", RUBY_METHOD_FUNC(quickfixTransportAddresses), 1);
  rb_define_module_function(mQuickfix, "_sessionAddresses", RUBY_METHOD_FUNC(quickfixSessionAddresses), 1);
  rb_define_module_function(mQuickfix, "_made", RUBY_METHOD_FUNC(quickfixMade), 1);
  rb_define_module_function(mQuickfix, "_madeSession", RUBY_METHOD_FUNC(quickfixMadeSession), 1);
  rb_define_module_function(mQuickfix, "_frees", RUBY_METHOD_FUNC(quickfixFrees), 0);
  rb_define_module_function(mQuickfix, "_sessionsFreed", RUBY_METHOD_FUNC(quickfixSessionsFreed), 0);
  rb_define_module_function(mQuickfix, "_dying", RUBY_METHOD_FUNC(quickfixDying), 2);
  rb_define_module_function(mQuickfix, "_dyingOver", RUBY_METHOD_FUNC(quickfixDyingOver), 2);
  rb_define_module_function(mQuickfix, "_dyingAt", RUBY_METHOD_FUNC(quickfixDyingAt), 1);
  rb_define_module_function(mQuickfix, "_dyingElsewhere", RUBY_METHOD_FUNC(quickfixDyingElsewhere), 1);
  rb_define_module_function(mQuickfix, "_deletesMade", RUBY_METHOD_FUNC(quickfixDeletesMade), 0);
  rb_define_module_function(mQuickfix, "_released", RUBY_METHOD_FUNC(quickfixReleased), 1);
  rb_define_module_function(mQuickfix, "_constructionStarted", RUBY_METHOD_FUNC(quickfixConstructionStarted), 1);
  rb_define_module_function(mQuickfix, "_constructionEnded", RUBY_METHOD_FUNC(quickfixConstructionEnded), 1);
  rb_define_module_function(mQuickfix, "_toItsEnd", RUBY_METHOD_FUNC(quickfixToItsEnd), 0);
  rb_define_module_function(mQuickfix, "_constructingElsewhere", RUBY_METHOD_FUNC(quickfixConstructingElsewhere), 1);
  rb_define_module_function(mQuickfix, "_constructions", RUBY_METHOD_FUNC(quickfixConstructions), 0);
  rb_define_module_function(mQuickfix, "_liveSessions", RUBY_METHOD_FUNC(quickfixLiveSessions), 0);
  rb_define_module_function(mQuickfix, "_viewAddress", RUBY_METHOD_FUNC(quickfixViewAddress), 1);
  rb_define_module_function(mQuickfix, "_viewNumber", RUBY_METHOD_FUNC(quickfixViewNumber), 0);
  rb_define_module_function(mQuickfix, "_logsKept", RUBY_METHOD_FUNC(QuickfixLogs::logsKept), 1);
  // The kept Logs' holder (QuickfixLogs): a root before it exists, so no GC can take it in between.
  rb_gc_register_address(&QuickfixLogs::s_holder);
  QuickfixLogs::s_holder = TypedData_Wrap_Struct(0, &QuickfixLogs::s_holderType, &QuickfixLogs::s_kept);
  rb_gc_register_address(&s_gvlSkipHook);
  rb_define_module_function(mQuickfix, "_forceNextGvlSkip", RUBY_METHOD_FUNC(forceNextGvlSkip), -1);
  // The group views' map (QuickfixViews): a root before it exists, so no GC can take it in between.
  rb_gc_register_address(&QuickfixViews::s_map);
  QuickfixViews::s_map = rb_class_new_instance(0, nullptr, rb_path2class("ObjectSpace::WeakMap"));
%}
