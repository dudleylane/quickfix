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
// SynchronizedApplication's methods (below, #239), and the callbacks take it back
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
// second pass (#224) -- or the finished transport, which it deletes as any
// other: KeepsArguments then finds no sessions, and pins nothing.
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

// stop() on a threaded transport joins the connection threads, whose callbacks run on the "quickfix
// callbacks" dispatcher, which needs the GVL. rb_thread_call_without_gvl2 skips the call when an
// interrupt is already pending (the #219 condition), and the generic wrapper would then run stop() with
// the GVL HELD, so the join waits on the dispatcher that waits for the GVL the join holds -- a deadlock
// (#220). So stop() returns false when withoutGvl skips it, for
// Quickfix::Initiator#stop / Acceptor#stop to retry like block(): the Ruby VM delivers a pending kill or
// raise, or clears a benign interrupt, at the loop edge, and the next attempt runs GVL-released, where
// the dispatcher runs and the join completes. Not block()'s unblock path -- stop() needs no stopper
// thread and must not set WithoutGvl::unblocked, which withGvl reads to drop callbacks on the thread.
// A stop() that ran releases the pin of a transport it left stopped (#256, #263), with the GVL held since it returned.
%exception FIX::Initiator::stop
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
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    return Qfalse;
  }
  QuickfixRunning::releaseIfStopped(arg1);
  redeliverKill();
}

%exception FIX::Acceptor::stop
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
    if(caught.caught)
    {
      $cleanup
      raiseCaught(caught);
      SWIG_fail;
    }
    return Qfalse;
  }
  QuickfixRunning::releaseIfStopped(arg1);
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
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BlockingRegistration registration(arg1);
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
  QuickfixCaught caught;
  if(tryRubyException([&]() mutable
  {
    BlockingRegistration registration(arg1);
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
#include <set>
#include <thread>
#include <cstdio>
#include <unistd.h>

// Exported by libruby, but declared only in its internal headers.
extern "C" int ruby_thread_has_gvl_p(void);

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

// A threaded transport's callback runs on the "quickfix callbacks" thread while the thread that made it waits, holding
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
// would. A call made from a callback the dispatcher runs for a threaded transport
// runs on the thread that made the callback, not here (#266, handOffWithoutGvl).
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
// after the dispatcher's callback. Ruby marks a thread when a kill first lands
// and ignores a second Thread#kill, and unwinding a killed thread needs $! to
// hold the tag, which rb_set_errinfo refuses to set; so the kill is never
// cleared, and goes on with rb_jump_tag.
namespace
{
// vm_core.h's TAG_FATAL, the tag Ruby ends a killed thread with.
const int killTag = 8;
thread_local bool t_deferredKill = false;
}

// A per-thread depth count of the Ruby callbacks running on this thread, bumped
// around every callback withGvl runs and the one the dispatcher runs.
// quickfix_ruby.rb's #close reads it through _inCallback and refuses when it is
// nonzero: deleting a transport under a callback's own stack is a use-after-free
// (#207). Each guard is destroyed before dispatcherLoop's rb_jump_tag and before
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
  BlockingRegistration(const void *t) : transport(t)
  {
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

// At exit Ruby frees every object in no particular order, so an initiator or
// acceptor freed after its store factory, log factory or application used them
// from its destructor (#105). quickfix_ruby.rb's at_exit hook, which runs while
// they are all alive, deletes each one through these instead: the Ruby object
// gives up the pointer, so its finalizer does nothing, and any later call on it
// raises ObjectPreviouslyDeleted. One whose block() or poll() is still running
// is not touched, nor one pinned running (#256, #263). The delete goes through
// QuickfixPins, as the finalizer's does, so the factories and the application it
// was made with are let go once it has run (#201, #223).
namespace QuickfixPins
{
template <class Transport> void destroyThenRelease(Transport *transport); // ../quickfix.i
}
namespace QuickfixRunning
{
bool isPinned(const void *transport); // below, after ../quickfix.i
}

template <typename Transport>
VALUE destroyTransport(VALUE object, swig_type_info *type)
{
  void *pointer = 0;
  if (!SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, type, 0)) || !pointer || isBlocking(pointer) ||
      QuickfixRunning::isPinned(pointer))
  {
    return Qfalse;
  }
  if (!SWIG_IsOK(SWIG_ConvertPtr(object, &pointer, type, SWIG_POINTER_RELEASE)) || !pointer)
  {
    return Qfalse;
  }
  QuickfixPins::destroyThenRelease(static_cast<Transport *>(pointer));
  return Qtrue;
}

VALUE destroyInitiator(VALUE, VALUE object) { return destroyTransport<FIX::Initiator>(object, SWIGTYPE_p_FIX__Initiator); }
VALUE destroyAcceptor(VALUE, VALUE object) { return destroyTransport<FIX::Acceptor>(object, SWIGTYPE_p_FIX__Acceptor); }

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

// A thread Ruby did not create -- a connection thread of a threaded transport --
// cannot enter Ruby at all, so its callbacks run on a Ruby thread made for them,
// the dispatcher, while it waits (#104). The dispatcher starts with the first
// adapter and waits for callbacks without the GVL; once it has ended, which
// happens when Ruby ends its threads at exit, callbacks from such threads are
// skipped, as a stopped transport thread's are.
// The waiting thread keeps the engine's locks it holds: a SynchronizedApplication's
// around its callbacks, and the session's around a Log's. Both are recursive, and in
// C++, where the callback runs on that thread, an engine call the callback makes --
// a reply sent from fromApp -- takes them again. Made on the dispatcher, the call
// waited for them while their owner waited for the callback, and the process hung
// (#266). So the dispatcher hands such a call back to the waiting thread, which runs
// it (handOffWithoutGvl), and a callback the call makes there comes back to the
// dispatcher, which runs it as one of its own while it waits.
namespace
{
struct Dispatch
{
  const std::function<void()> *callback;
  std::exception_ptr error;
  bool done = false;
  // A call the callback made, handed to the waiting thread, and whether that thread has run it (#266).
  WithoutGvl *call = nullptr;
  bool callDone = false;
  // A callback the call made on the waiting thread, sent back for the dispatcher to run while it waits for the call.
  Dispatch *nested = nullptr;
  // Notified, under g_dispatchMutex, of each change above. Only the two threads this dispatch concerns wait on it --
  // the one waiting for the callback, and the dispatcher waiting for a call it handed over -- where one variable for
  // every dispatch woke every waiting connection thread at each step, and each reply takes several (#266). The waiter
  // destroys it on return, which it can only reach once the notifying thread has let go of g_dispatchMutex.
  std::condition_variable changed;
};

std::mutex g_dispatchMutex;
std::condition_variable g_dispatchQueued;
std::deque<Dispatch *> g_dispatchQueue;
Dispatch *g_dispatching = nullptr;
bool g_dispatcherRunning = false;
bool g_dispatcherWoken = false;

// Without the GVL: takes the next callback, or returns none when Ruby wakes the
// dispatcher to deliver an interrupt.
void *waitForDispatch(void *)
{
  std::unique_lock<std::mutex> lock(g_dispatchMutex);
  g_dispatchQueued.wait(lock, []() { return !g_dispatchQueue.empty() || g_dispatcherWoken; });
  g_dispatcherWoken = false;
  if (g_dispatchQueue.empty())
  {
    return nullptr;
  }
  g_dispatching = g_dispatchQueue.front();
  g_dispatchQueue.pop_front();
  return g_dispatching;
}

void wakeDispatcher(void *)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  g_dispatcherWoken = true;
  g_dispatchQueued.notify_all();
}

void finishDispatch(Dispatch *dispatch)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  dispatch->done = true;
  g_dispatching = nullptr;
  dispatch->changed.notify_all();
}

// Nothing with a destructor lives across a longjmp out of this frame:
// rb_thread_check_ints leaves it that way when the thread is killed, after which
// dispatcherEnded releases whatever was waiting. The one object with a destructor
// here, the InCallbackGuard below, is scoped to the callback and destroyed before
// finishDispatch and the redeliverKill rb_jump_tag; a kill landing in the callback
// is deferred until then, so it cannot longjmp while the guard is alive.
VALUE dispatcherLoop(VALUE)
{
  for (;;)
  {
    Dispatch *dispatch = static_cast<Dispatch *>(rb_thread_call_without_gvl2(waitForDispatch, 0, wakeDispatcher, 0));
    rb_thread_check_ints();
    if (dispatch)
    {
      try
      {
        // Destroyed at the end of this scope, before finishDispatch and the
        // redeliverKill rb_jump_tag below, so a deferred kill cannot skip it.
        InCallbackGuard inCallbackGuard;
        CallbackFrame callbackFrame;
        t_runningDispatch = dispatch;
        (*dispatch->callback)();
      }
      catch (...)
      {
        dispatch->error = std::current_exception();
      }
      t_runningDispatch = nullptr;
      finishDispatch(dispatch);
      redeliverKill();
    }
  }
  return Qnil;
}

VALUE dispatcherEnded(VALUE)
{
  std::lock_guard<std::mutex> lock(g_dispatchMutex);
  g_dispatcherRunning = false;
  if (g_dispatching)
  {
    g_dispatching->done = true;
    g_dispatching->changed.notify_all();
    g_dispatching = nullptr;
  }
  for (Dispatch *dispatch : g_dispatchQueue)
  {
    dispatch->done = true;
    dispatch->changed.notify_all();
  }
  g_dispatchQueue.clear();
  return Qnil;
}

VALUE dispatcherMain(void *) { return rb_ensure(dispatcherLoop, Qnil, dispatcherEnded, Qnil); }

VALUE g_dispatcherThread = Qnil;

// Called with the GVL, which serialises it.
void startDispatcher()
{
  if (g_dispatcherThread != Qnil)
  {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_dispatchMutex);
    g_dispatcherRunning = true;
  }
  g_dispatcherThread = rb_thread_create(dispatcherMain, 0);
  rb_gc_register_address(&g_dispatcherThread);
  rb_funcall(g_dispatcherThread, rb_intern("name="), 1, rb_str_new_cstr("quickfix callbacks"));
}

// quickfix_ruby.rb refuses to stop a threaded transport on this thread (#111).
VALUE callbackThread(VALUE) { return g_dispatcherThread; }

// On the waiting thread, without the GVL: runs a call the dispatcher handed back (#266). A callback the call makes
// goes back to the dispatcher through this dispatch, not the queue, which the dispatcher does not read while it waits.
// What the call throws is handed back with its result, as runWithoutGvl hands it back.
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

// Waits for the dispatcher to run the callback, and meanwhile runs each call the callback hands back (#266).
void dispatch(const std::function<void()> &callback)
{
  Dispatch dispatch{&callback};
  {
    std::unique_lock<std::mutex> lock(g_dispatchMutex);
    if (!g_dispatcherRunning)
    {
      return;
    }
    if (t_servingDispatch)
    {
      t_servingDispatch->nested = &dispatch;
      t_servingDispatch->changed.notify_all();
    }
    else
    {
      g_dispatchQueue.push_back(&dispatch);
      g_dispatchQueued.notify_all();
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
}

// With the GVL, on the dispatcher, for a callback a handed-back call made (#266): runs it as dispatcherLoop runs one.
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
    (*nested->callback)();
  }
  catch (...)
  {
    nested->error = std::current_exception();
  }
  t_runningDispatch = outer;
  return nullptr;
}

// Without the GVL, on the dispatcher, for a call a callback it runs made (#266): hands the call to the thread waiting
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
// hands the call to the dispatcher.
void withGvl(const std::function<void()> &callback)
{
  if (t_deferredKill)
  {
    return;
  }
  if (ruby_thread_has_gvl_p())
  {
    InCallbackGuard inCallbackGuard;
    CallbackFrame callbackFrame;
    callback();
    return;
  }
  if (!ruby_native_thread_p())
  {
    dispatch(callback);
    return;
  }
  if (t_withoutGvl && t_withoutGvl->unblocked)
  {
    return;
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
}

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
    startDispatcher();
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
    withGvl([&]() { m_application.onCreate(sessionID); });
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
    withGvl([&]() {
      if (acceptorSession)
      {
        m_loggedOn.insert(sessionID);
        pinSelf();
      }
      m_application.onLogon(sessionID);
    });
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
    withGvl([&]() { m_application.toAdmin(message, sessionID); });
  }
  void toApp(FIX::Message &message, const FIX::SessionID &sessionID) EXCEPT(FIX::DoNotSend) override
  {
    withGvl([&]() { m_application.toApp(message, sessionID); });
  }
  void fromAdmin(const FIX::Message &message, const FIX::SessionID &sessionID)
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::RejectLogon) override
  {
    withGvl([&]() { m_application.fromAdmin(message, sessionID); });
  }
  void fromApp(const FIX::Message &message, const FIX::SessionID &sessionID)
      EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override
  {
    withGvl([&]() { m_application.fromApp(message, sessionID); });
  }

private:
  explicit RubyApplication(FIX::Application &application) : m_application(application) {}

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
    startDispatcher();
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
    withGvl([&]() { log = m_factory.create(); keepLog(m_factory, log); });
    return wrap(log);
  }
  FIX::Log *create(const FIX::SessionID &sessionID) override
  {
    FIX::Log *log = nullptr;
    withGvl([&]() { log = m_factory.create(sessionID); keepLog(m_factory, log); });
    return wrap(log);
  }
  void destroy(FIX::Log *log) override
  {
    RubyLog *adapter = dynamic_cast<RubyLog *>(log);
    FIX::Log *inner = adapter ? &adapter->log() : log;
    withGvl([&]() { m_factory.destroy(inner); releaseLog(m_factory, inner); });
    delete adapter;
  }

private:
  explicit RubyLogFactory(FIX::LogFactory &factory) : m_factory(factory) {}

  static FIX::Log *wrap(FIX::Log *log)
  {
    return log && dynamic_cast<Swig::Director *>(log) ? new RubyLog(*log) : log;
  }

  // The engine keeps each Log a factory creates until it destroys it, but nothing kept the script's Log, and the GC
  // freed it under the engine (#205). Keep it alive from the factory's own Ruby object, which #201 pins for the
  // transport's life, keyed by the C++ Log the engine holds and counted per address (a factory may return one Log
  // for several sessions). Under the GVL, as withGvl holds it.
  static VALUE logs(FIX::LogFactory &factory, bool make)
  {
    Swig::Director *director = dynamic_cast<Swig::Director *>(&factory);
    if (!director)
    {
      return Qnil;
    }
    VALUE self = director->swig_get_self();
    VALUE kept = rb_ivar_get(self, rb_intern("@quickfixLogs"));
    if (!RB_TYPE_P(kept, T_HASH))
    {
      if (!make)
      {
        return Qnil;
      }
      kept = rb_hash_new();
      rb_ivar_set(self, rb_intern("@quickfixLogs"), kept);
    }
    return kept;
  }
  static VALUE key(FIX::Log *log) { return ULL2NUM(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(log))); }
  static void keepLog(FIX::LogFactory &factory, FIX::Log *log)
  {
    Swig::Director *director = dynamic_cast<Swig::Director *>(log);
    VALUE kept = logs(factory, true);
    if (!director || NIL_P(kept))
    {
      return;
    }
    VALUE entry = rb_hash_aref(kept, key(log));
    if (NIL_P(entry))
    {
      rb_hash_aset(kept, key(log), rb_ary_new_from_args(2, director->swig_get_self(), INT2FIX(1)));
    }
    else
    {
      rb_ary_store(entry, 1, INT2FIX(FIX2INT(rb_ary_entry(entry, 1)) + 1));
    }
  }
  // Allocates nothing and raises nothing: destroy runs in the GC's teardown and the at_exit hook. On the release that
  // drops the keep, give the Log's Ruby object back the ownership create disowned, with SWIG's own inverse, so
  // collecting it deletes the C++ director the engine is now done with (#213). swig_release_ownership returns what
  // create recorded; SWIG_Ruby_AcquirePtr writes dfree unconditionally, so only re-own when there is a record
  // (datafree non-null) -- a borrowed Log a factory never owned keeps dfree 0 and is not double-freed.
  static void releaseLog(FIX::LogFactory &factory, FIX::Log *log)
  {
    VALUE kept = logs(factory, false);
    if (NIL_P(kept))
    {
      return;
    }
    VALUE entry = rb_hash_aref(kept, key(log));
    if (NIL_P(entry))
    {
      return;
    }
    int count = FIX2INT(rb_ary_entry(entry, 1)) - 1;
    if (count <= 0)
    {
      if (Swig::Director *director = dynamic_cast<Swig::Director *>(&factory))
      {
        swig_ruby_owntype own = director->swig_release_ownership(log);
        if (own.datafree)
        {
          SWIG_Ruby_AcquirePtr(rb_ary_entry(entry, 0), own);
        }
      }
      rb_hash_delete(kept, key(log));
    }
    else
    {
      rb_ary_store(entry, 1, INT2FIX(count));
    }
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
// stop() never runs on a threaded transport's own thread here, whose callbacks run on the dispatcher, where stop()
// raises (#111), so a stop() that returns has joined the threads. destroyTransport refuses a pinned transport; #close
// and the at_exit hook stop it first, which releases it. Nothing else is left running between calls: a reactor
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

// After a stop() that ran: releases the pin once the transport is stopped.
template <class Transport> void releaseIfStopped(Transport *transport)
{
  if (transport && transport->isStopped())
  {
    rb_hash_delete(s_pinned, key(transport));
  }
}

// After a block() that ran: pins the transport if block() left it running -- a threaded acceptor's, which returns
// once its listeners are started (#263) -- and otherwise releases its pin once stopped.
template <class Transport> void settleAfterBlock(VALUE self, Transport *transport)
{
  if (!transport)
  {
    return;
  }
  if (transport->isStopped())
  {
    rb_hash_delete(s_pinned, key(transport));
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
namespace QuickfixViews
{
// The group views handed out (#196; ../quickfix.i). An ObjectSpace::WeakMap holds each view, mapped to the address
// of its group, so a view still goes when Ruby collects it: Ruby's C API has no weak reference of its own. The
// counts, by address, serve the fast check and say when the map needs walking: they never miss a view that has not
// been ended, and may count views collected since the last walk recounted them. A walk ends the views of the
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

static const void *addressOf(VALUE value) { return reinterpret_cast<const void *>(NUM2ULL(value)); }

struct Walk
{
  const std::unordered_set<const void *> *doomed;
  // The views not ended, each followed by its address, when the map is to be replaced: an array made with room for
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
static VALUE walkView(RB_BLOCK_CALL_FUNC_ARGLIST(view, data))
{
  Walk *walk = reinterpret_cast<Walk *>(data);
  ++walk->entries;
  if (!DATA_PTR(argv[0]))
    return Qnil;
  const void *address = addressOf(argv[1]);
  if (walk->doomed && walk->doomed->count(address))
  {
    if (quickfixEndView(argv[0]))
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
      rb_ary_push(walk->kept, argv[1]);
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
    VALUE view = RARRAY_AREF(kept, i);
    VALUE address = RARRAY_AREF(kept, i + 1);
    auto store = [&]() { rb_funcall(map, rb_intern("[]="), 2, view, address); };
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
  auto store = [&]() { rb_funcall(s_map, rb_intern("[]="), 2, view, ULL2NUM(reinterpret_cast<uintptr_t>(address))); };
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
  rb_define_module_function(mQuickfix, "_callbackThread", RUBY_METHOD_FUNC(callbackThread), 0);
  rb_define_module_function(mQuickfix, "_inCallback", RUBY_METHOD_FUNC(inCallback), 0);
  rb_define_module_function(mQuickfix, "_endView", RUBY_METHOD_FUNC(quickfixTestEndView), 1);
  rb_define_module_function(mQuickfix, "_viewCount", RUBY_METHOD_FUNC(quickfixTestViewCount), 0);
  rb_define_module_function(mQuickfix, "_viewEntries", RUBY_METHOD_FUNC(quickfixTestViewEntries), 0);
  rb_define_module_function(mQuickfix, "_viewsLanded", RUBY_METHOD_FUNC(quickfixTestViewsLanded), 0);
  rb_define_module_function(mQuickfix, "_transportAddresses", RUBY_METHOD_FUNC(quickfixTransportAddresses), 1);
  rb_define_module_function(mQuickfix, "_sessionAddresses", RUBY_METHOD_FUNC(quickfixSessionAddresses), 1);
  rb_define_module_function(mQuickfix, "_liveSessions", RUBY_METHOD_FUNC(quickfixLiveSessions), 0);
  rb_define_module_function(mQuickfix, "_viewAddress", RUBY_METHOD_FUNC(quickfixViewAddress), 1);
  rb_gc_register_address(&s_gvlSkipHook);
  rb_define_module_function(mQuickfix, "_forceNextGvlSkip", RUBY_METHOD_FUNC(forceNextGvlSkip), -1);
  // The group views' map (QuickfixViews): a root before it exists, so no GC can take it in between.
  rb_gc_register_address(&QuickfixViews::s_map);
  QuickfixViews::s_map = rb_class_new_instance(0, nullptr, rb_path2class("ObjectSpace::WeakMap"));
%}
