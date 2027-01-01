%{
#include <cstdio>
#include <exception>
#include <pthread.h>
#include <unistd.h>

// #226: before 3.14, once the interpreter has begun finalizing, CPython ends any other thread that takes the GIL
// with pthread_exit -- a forced unwind through every frame the thread is in. Two of the binding's frames cannot be
// unwound so, and turned a daemon thread's exit at the end of the program into an abort:
// - a wrapper retaking the GIL as poll(), block() or any call that releases it returns: the unwind reached
//   tryPythonException's catch(...), which stopped it, and glibc ends the process when a thread's exit is not
//   rethrown -- or, when the exit had begun below in the engine, the wrapper's GIL guard took the GIL again in its
//   destructor during the unwind: a second thread exit there, std::terminate;
// - a callback running Python code: the unwind reached the director's PyObject holders, whose destructors take the
//   GIL (SWIG's runtime) -- the same terminate.
// At both, a Sentry stops the unwind where it would enter those frames and hangs the thread instead, as Python 3.14
// does itself (gh-87135): it touches nothing more, and the process exits around it. The binding never decides to end
// or hang a thread; it only keeps CPython's own exit out of the frames that cannot take it. A director taking the GIL
// for a callback is left to CPython: the unwind from there runs back through the engine's frames, which unwind
// cleanly, either to a wrapper below, which hangs the thread, or to the start of an engine thread, which ends as
// CPython means it to -- so a stop() that joins that thread, run during finalization, still returns.
namespace QuickfixExit
{
[[noreturn]] inline void hang()
{
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
  for (;;)
    pause();
}
// Guards a call into CPython that can end the thread there: hangs the thread if the call is left by an unwind that
// is no C++ exception -- the thread's exit -- before the unwind leaves the call. A destructor, not a catch: a catch
// of the thread's exit inside another catch handler (the engine sends a reject from one, and a callback runs under
// it) ends the process, since the C++ runtime cannot hold the exit over an exception already caught. A C++ exception
// passes as before.
class Sentry
{
  int exceptions = std::uncaught_exceptions();
  bool returned = false;

public:
  void done() { returned = true; }
  ~Sentry()
  {
    if (!returned && std::uncaught_exceptions() == exceptions)
      hang();
  }
};
// A director's upcall into Python: the callback's code takes the GIL back in CPython's eval loop, which can end the
// thread there, and the unwind would reach the director's PyObject holders, whose destructors take the GIL. swig.sh
// runs every upcall through this.
template <class Call> PyObject *upcall(Call call)
{
  Sentry sentry;
  PyObject *result = call();
  sentry.done();
  return result;
}
}

// SWIG's guard for a call that releases the GIL (SWIG_Python_Thread_Allow), but taking the GIL back under a Sentry.
// Defined here, after SWIG's runtime and before every wrapper, which use the macros.
class QuickfixThreadAllow
{
  bool status;
  PyThreadState *save;

public:
  void end()
  {
    if (status)
    {
      status = false;
      QuickfixExit::Sentry sentry;
      PyEval_RestoreThread(save);
      sentry.done();
    }
  }
  QuickfixThreadAllow() : status(true), save(PyEval_SaveThread()) {}
  ~QuickfixThreadAllow() { end(); }
};
#undef SWIG_PYTHON_THREAD_BEGIN_ALLOW
#undef SWIG_PYTHON_THREAD_END_ALLOW
#define SWIG_PYTHON_THREAD_BEGIN_ALLOW QuickfixThreadAllow _swig_thread_allow
#define SWIG_PYTHON_THREAD_END_ALLOW _swig_thread_allow.end()

// An exception a Python callback lets out, other than the FIX exceptions the
// engine expects, ends the process (#122). Py_Exit would finalize the
// interpreter, deleting the module's transports under the engine threads still
// running in them; it crashed on the reactor transports. So print the exception
// as Python prints an uncaught one, flush Python's and C's buffered output, and
// _exit, which runs no finalizer. PyErr_Print would itself call Py_Exit for a
// SystemExit, so that one is handled here: its code is the exit status.
[[noreturn]] void exitOnCallbackError()
{
  int status = 1;
  if( PyErr_ExceptionMatches(PyExc_SystemExit) )
  {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_NormalizeException( &ptype, &pvalue, &ptraceback );
    PyObject *code = pvalue ? PyObject_GetAttrString( pvalue, "code" ) : nullptr;
    if( code == Py_None )
      status = 0;
    else if( code && PyLong_Check(code) )
      status = static_cast<int>( PyLong_AsLong(code) );
    else if( code )
    {
      PyObject *err = PySys_GetObject( "stderr" );
      if( err && err != Py_None && PyFile_WriteObject( code, err, Py_PRINT_RAW ) == 0 )
        PyFile_WriteString( "\n", err );
    }
    Py_XDECREF( code );
    Py_XDECREF( ptype );
    Py_XDECREF( pvalue );
    Py_XDECREF( ptraceback );
    PyErr_Clear();
  }
  else
  {
    PyErr_Print();
  }
  for( const char *name : { "stdout", "stderr" } )
  {
    PyObject *stream = PySys_GetObject( name );
    if( stream && stream != Py_None )
      Py_XDECREF( PyObject_CallMethod( stream, "flush", nullptr ) );
    PyErr_Clear();
  }
  fflush( nullptr );
  _exit( status );
}

// Throws into the engine, as the C++ exception it holds, a FIX exception a
// Python callback raised. PyErr_Fetch gave the caller the type, the value and
// the traceback as new references, and the throw leaves the caller, so they
// are released here, by a destructor: after the throw has copied the C++
// exception out of the value's proxy, which owns it, and whether or not that
// copy succeeds.
template <class E>
[[noreturn]] void throwToEngine( void *exception, PyObject *ptype, PyObject *pvalue, PyObject *ptraceback )
{
  struct Fetched
  {
    PyObject *type, *value, *traceback;
    ~Fetched()
    {
      Py_XDECREF( type );
      Py_XDECREF( value );
      Py_XDECREF( traceback );
    }
  } fetched{ ptype, pvalue, ptraceback };
  throw *static_cast<E *>( exception );
}

// The engine keeps each Log a factory creates until it destroys it, but nothing kept the script's Log, and the GC
// freed it under the engine (#205). Keep it on the factory's own Python object, which #201 pins for the transport's
// life, in a _quickfixLogs dict keyed by the C++ Log the engine holds and counted per address (a factory may return
// one Log for several sessions). The C++ Log is used only as a key, so it is a void *. Under the GIL.
static void keepLog( PyObject *factory, void *log, PyObject *pyLog )
{
  if( !factory || !pyLog ) return;
  PyObject *logs = PyObject_GetAttrString( factory, "_quickfixLogs" );
  if( !logs )
  {
    PyErr_Clear();
    logs = PyDict_New();
    if( !logs ) { PyErr_Clear(); return; }
    PyObject_SetAttrString( factory, "_quickfixLogs", logs );
  }
  PyObject *key = PyLong_FromVoidPtr( log );
  if( key )
  {
    PyObject *entry = PyDict_GetItem( logs, key );
    if( entry )
    {
      PyObject *count = PyLong_FromLong( PyLong_AsLong( PyList_GET_ITEM( entry, 1 ) ) + 1 );
      if( count ) PyList_SetItem( entry, 1, count );
    }
    else
    {
      PyObject *pair = PyList_New( 2 ), *one = PyLong_FromLong( 1 );
      if( pair && one )
      {
        Py_INCREF( pyLog );
        PyList_SET_ITEM( pair, 0, pyLog );
        PyList_SET_ITEM( pair, 1, one );
        PyDict_SetItem( logs, key, pair );
      }
      else Py_XDECREF( one );
      Py_XDECREF( pair );
    }
    Py_DECREF( key );
  }
  PyErr_Clear();
  Py_DECREF( logs );
}

// Returns an owned reference to the Log create returned, if it is still kept, and drops the keep once destroy has
// been called for it as many times as create made it; otherwise NULL, for the caller to make a fresh proxy. Sets
// *dropped when this release drops the keep (the last one), so the caller gives the proxy back the ownership create
// disowned and its collection deletes the C++ director (#213). Leaves no Python error set: destroy runs in the GC's
// teardown and at the interpreter's exit.
static PyObject *releaseLog( PyObject *factory, void *log, int *dropped )
{
  PyObject *result = NULL;
  if( dropped ) *dropped = 0;
  if( factory )
  {
    PyObject *logs = PyObject_GetAttrString( factory, "_quickfixLogs" );
    if( logs )
    {
      PyObject *key = PyLong_FromVoidPtr( log );
      PyObject *entry = key ? PyDict_GetItem( logs, key ) : NULL;
      if( entry )
      {
        result = PyList_GET_ITEM( entry, 0 );
        Py_XINCREF( result );
        long count = PyLong_AsLong( PyList_GET_ITEM( entry, 1 ) ) - 1;
        if( count <= 0 ) { PyDict_DelItem( logs, key ); if( dropped ) *dropped = 1; }
        else { PyObject *c = PyLong_FromLong( count ); if( c ) PyList_SetItem( entry, 1, c ); }
      }
      Py_XDECREF( key );
      Py_DECREF( logs );
    }
  }
  PyErr_Clear();
  return result;
}
%}

%exception
{
  if(!tryPythonException([&]() mutable 
  { 
    $action
    return true;
  fail:
    return false;
  })) 
  {
    SWIG_fail;
  }
}

%typemap(in) std::string& (std::string temp) {
  // PyUnicode_AsUTF8 fails, with a TypeError set, for anything but a str;
  // constructing a std::string from its null aborted the process (#124).
  const char *utf8 = PyUnicode_AsUTF8($input);
  if( !utf8 )
    SWIG_fail;
  temp = std::string(utf8);
  $1 = &temp;
}

%typemap(argout) std::string& {
  if( std::string("$1_type") == "std::string &" )
  {
    if( !PyDict_Check(resultobj) )
    {
      Py_XDECREF(resultobj);
      resultobj = PyDict_New();
    }
    // PyDict_SetItem takes its own references to both.
    PyObject *key = PyLong_FromSsize_t(PyDict_Size(resultobj));
    PyObject *value = PyUnicode_FromString($1->c_str());
    PyDict_SetItem( resultobj, key, value );
    Py_XDECREF(key);
    Py_XDECREF(value);
  }
}

%typemap(in) int& (int temp) {
  if( !SWIG_IsOK(SWIG_AsVal_int($input, &temp)) )
    SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum must be an int");
  $1 = &temp;
}

%typemap(argout) int& {
  if( std::string("$1_type") == "int &" )
  {
    if( !PyDict_Check(resultobj) )
    {
      Py_XDECREF(resultobj);
      resultobj = PyDict_New();
    }
    PyObject *key = PyLong_FromSsize_t(PyDict_Size(resultobj));
    PyObject *value = PyLong_FromLong(*$1);
    PyDict_SetItem( resultobj, key, value );
    Py_XDECREF(key);
    Py_XDECREF(value);
  }
}

// A DataDictionary lookup that finds nothing returns None. The out-parameter
// typemaps above replace the bool with a dict of the outputs, so a miss looked
// like a hit: getFieldName(999, "") was {0: ''} (#124). A hit keeps the dict.
%typemap(ret) bool FIX::DataDictionary::getFieldName, bool FIX::DataDictionary::getFieldTag,
              bool FIX::DataDictionary::getValueName, bool FIX::DataDictionary::getNameValue,
              bool FIX::DataDictionary::getGroup {
  if( !$1 )
  {
    Py_XDECREF($result);
    $result = Py_None;
    Py_INCREF(Py_None);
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

%extend FIX::UtcTimeStamp {
  PyObject *getDateTime() {
      int y, m, d, h, mi, s, fs;
      $self->getYMD(y, m, d);
      $self->getHMS(h, mi, s, fs, 6);
      return PyDateTime_FromDateAndTime(y, m, d, h, mi, s, fs);
  }
}

%rename(FIXException) FIX::Exception;

// A view holds its owner in an attribute, and a call whose result is its argument returns the argument, so
// neither outlives what it points into (#194; ../quickfix.i). SWIG calls the result val. Features go before the
// %include: one declared after the class has been read does not apply.
%define QUICKFIX_PYTHON_KEEPS_OWNER(method)
%feature("pythonappend") method %{_quickfix_own_view(val, self)%}
%enddef
QUICKFIX_PYTHON_KEEPS_OWNER(FIX::Message::getHeader)
QUICKFIX_PYTHON_KEEPS_OWNER(FIX::Message::getTrailer)
QUICKFIX_PYTHON_KEEPS_OWNER(FIX::FieldMap::getGroupRef)
QUICKFIX_PYTHON_KEEPS_OWNER(FIX::FieldMap::getGroupPtr)
QUICKFIX_PYTHON_KEEPS_OWNER(FIX::SessionSettings::get)
%feature("pythonappend") FIX::FieldMap::getField %{if len(args) == 1 and isinstance(args[0], FieldBase): val = args[0]%}
// C++'s += returns nothing, so Python would put None into the variable. SWIG also has such a call take the object from
// Python, for the pointer that it expects back, and nobody would free it then (#373).
%define QUICKFIX_PLUS(TYPE)
%nodelobject FIX::TYPE::operator+=;
%feature("pythonappend") FIX::TYPE::operator+= %{val = self%}
%enddef
QUICKFIX_PLUS(DateTime)
QUICKFIX_PLUS(UtcTimeOnly)
QUICKFIX_PLUS(LocalTimeOnly)
%feature("pythonappend") FIX::FieldMap::getGroup %{val = group%}
%feature("pythonappend") FIX::Message::getGroup %{val = group%}
%feature("pythonappend") FIX::Header::getGroup %{val = group%}
%feature("pythonappend") FIX::Trailer::getGroup %{val = group%}
%feature("pythonappend") FIX::Group::getGroup %{val = group%}

// A view keeps its owner (#194). If the owner is a callback's Message, or a view already tied to one, this view
// points into the same engine object, which the next parse reuses and frees (#199): tie it to that callback, so
// the frame in the director ends it when the callback returns. The tie is the proxy's view list (set on it by
// QuickfixCallbackFrame); the view's `this` -- a SwigPyObject, which has no back-reference and is what the #196
// registry already holds -- goes in it, not the view, so the proxy stays acyclic and dies by refcount when the
// callback returns, as it did before. getGroup is a deep copy into the script's own group, not a view, so it is
// not routed through here: a view taken from that copy points into memory the script owns and must not be ended.
%pythoncode %{
def _quickfix_own_view(val, self):
    val._quickfixOwner = self
    _views = getattr(self, '_quickfixCallbackViews', None)
    if _views is not None:
        _views.append(val.this)
        val._quickfixCallbackViews = _views
%}

// A proxy whose C++ pointer is null -- a view the binding has ended, because what it pointed at was destroyed
// (quickfixEndView) -- raises ReferenceError wherever it is passed, as self or as a pointer argument. SWIG's own
// typemap (typemaps/swigtype.swg, copied here with the one test added) converted it to a null pointer: a method ran
// on nullptr, and a pointer argument read it as none, as setString does a dictionary. None still passes as a null
// pointer, and a reference argument raises already (SWIG's null-reference check).
%typemap(in, noblock=1) SWIGTYPE * (void *argp = 0, int res = 0) {
  res = SWIG_ConvertPtr($input, &argp, $descriptor, $disown | %convertptr_flags);
  if (!SWIG_IsOK(res)) {
    %argument_fail(res, "$type", $symname, $argnum);
  }
  if (!argp && $input != Py_None) {
    PyErr_SetString(PyExc_ReferenceError, "in method '$symname', argument $argnum: what it refers to was destroyed");
    SWIG_fail;
  }
  $1 = %reinterpret_cast(argp, $ltype);
}

%{
// Ends a view: a proxy that owns nothing, of an object that is destroyed or about to be. Its pointer becomes null,
// so any later use raises (the typemap above). An owner is never ended: its pointer is what frees its object.
bool quickfixEndView(PyObject *view)
{
  SwigPyObject *proxy = SWIG_Python_GetSwigThis(view);
  if (!proxy || proxy->own)
    return false;
  proxy->ptr = 0;
  return true;
}
%}
// For the tests: fix._endView(view) ends view, and says whether it could. With the GIL: finding a proxy's object
// reads its attributes.
%rename(_endView) quickfixTestEndView;
%nothread quickfixTestEndView;
%inline %{
bool quickfixTestEndView(PyObject *view) { return quickfixEndView(view); }
%}

%{
// #199: a callback's Message proxy (obj0 in the SwigDirector upcall) is a non-owning view of the engine's own
// object. Inbound (fromApp/fromAdmin) it is Session::next's thread_local message, reused on the next parse and
// freed when the thread exits; the group views taken from it point into parsed groups the next parse frees
// (Message::clear -> FieldMap::clear). Nothing ended one the script kept past the callback -- the #196 registry,
// keyed by a group's address, is driven only by a binding call that destroys the group, never by the engine's
// own reuse. End the proxy and the views taken from it when the callback returns. By proxy, not by address:
// outbound (toApp/toAdmin) obj0 may alias the script's own message, and a view the script took of its own message
// is registered under the same group address, so ending by address would end a still-valid own-view (hazard B).
// obj0 is a distinct Python object per callback; only views whose owner-chain roots at it carry its view list
// (quickfix.py _quickfix_own_view), so an own-view, owned by the script's own Message, is left alone.
//
// The frame is declared in the directorin typemap, so it lives in the director's inner block: its destructor runs
// after the callback with the GIL held (the SWIG_Python_Thread_Block from SWIG_PYTHON_THREAD_BEGIN_BLOCK is
// declared first and released last) and obj0 alive (the frame, declared after obj0, is destroyed before it) -- on
// the normal return, on the C++ throw throwToEngine makes for a FIX exception the engine expects (which has
// already PyErr_Fetch'd the error, so none is set), and on the DirectorException the 'self' uninitialized check
// raises with a Python error still set (which is why the destructor must not clear one). A non-FIX callback
// exception ends the process through exitOnCallbackError's _exit, so a destructor skipped there is moot. The
// destructor looks up nothing and cannot fail: it holds the view list itself, ends each view's proxy (a pointer
// null via SWIG_Python_GetSwigThis, which raises nothing and sets no error) and obj0's, then empties the list.
static PyObject *quickfixCallbackViewsName = nullptr; // interned "_quickfixCallbackViews"; %init sets it

class QuickfixCallbackFrame
{
public:
  explicit QuickfixCallbackFrame(PyObject *proxy) : m_proxy(proxy), m_views(nullptr)
  {
    if (!proxy || !quickfixCallbackViewsName)
      return;
    m_views = PyList_New(0);
    if (!m_views)
    {
      PyErr_Clear();
      return;
    }
    if (PyObject_SetAttr(proxy, quickfixCallbackViewsName, m_views) < 0)
    {
      PyErr_Clear();
      Py_CLEAR(m_views); // no list to tie views to; the destructor still ends m_proxy
    }
  }
  ~QuickfixCallbackFrame()
  {
    // GIL held, m_proxy alive. A Python error may be set (the 'self' uninitialized DirectorException unwinds
    // through here); touch nothing that reads or clears it. quickfixEndView and PyList_* below do neither.
    if (m_views)
    {
      Py_ssize_t n = PyList_GET_SIZE(m_views);
      for (Py_ssize_t i = 0; i < n; ++i)
        quickfixEndView(PyList_GET_ITEM(m_views, i)); // each is a view's `this` SwigPyObject
      if (n)
        PyList_SetSlice(m_views, 0, n, nullptr); // empty it, so no view's `this` outlives the callback
      Py_CLEAR(m_views);
    }
    if (m_proxy)
      quickfixEndView(m_proxy);
  }
  QuickfixCallbackFrame(const QuickfixCallbackFrame &) = delete;
  QuickfixCallbackFrame &operator=(const QuickfixCallbackFrame &) = delete;

private:
  PyObject *m_proxy; // borrowed: obj0 outlives the frame (destroyed after it)
  PyObject *m_views; // owned
};
%}

// The callback's Message proxy: made non-owning as the default directorin would (a view of the engine's object),
// then a frame in the director's inner block ends it and the views taken from it when the callback returns (#199).
%typemap(directorin, noblock=1) FIX::Message &, const FIX::Message & {
  $input = SWIG_NewPointerObj(SWIG_as_voidptr(&$1), $descriptor(FIX::Message *), 0);
  QuickfixCallbackFrame _qfCallbackFrame($input);
}

// A call that destroys a group a view may point at (#196; ../quickfix.i): the exception translation above, with
// BEFORE ahead of $action. $action releases the GIL only inside itself (-threads), so BEFORE, and the destructor of
// anything it declares, run with it.
%define QUICKFIX_VIEWS_EXCEPTION(decl, BEFORE)
%exception decl
{
  if(!tryPythonException([&]() mutable
  {
    BEFORE
    $action
    return true;
  fail:
    return false;
  }))
  {
    SWIG_fail;
  }
}
%enddef
%define QUICKFIX_VIEWS_SESSION_EXCEPTION(decl, BEFORE)
QUICKFIX_VIEWS_EXCEPTION(decl, BEFORE)
%enddef

// A group's view is registered, so the calls that destroy its group can end it (QuickfixViews, below). One that
// cannot be is not handed out: the call raises instead.
%typemap(ret, noblock=1) FIX::FieldMap &getGroupRef, FIX::FieldMap *getGroupPtr {
  if ($1 && $result && !QuickfixViews::registerView($result, $1)) {
    Py_DECREF($result);
    $result = NULL;
  }
}

// So is what a transport hands out of itself, apart from the group views (#197; QuickfixTransportViews below), so
// that its destructor, or its constructor when it throws, can end them. One that may not be handed out
// (QuickfixTransportViews::mayKeep) is returned as None, as what is not there is. getLog's result is not a view when
// it is a director: that is the script's own Log, which its LogFactory made.
%typemap(ret, noblock=1) FIX::Session *lookupSession, FIX::Session *registerSession, FIX::Session *getSession {
  if ($1 && $result) {
    int kept = QuickfixTransportViews::registerView($result, $1, true);
    if (kept <= 0) {
      Py_DECREF($result);
      $result = kept < 0 ? NULL : SWIG_Py_Void();
    }
  }
}
// Session.registerSession registers only a session a lookup would hand out (QuickfixTransportViews::mayRegister),
// returning None for any other, with the GIL held from the check through the registration.
%nothread FIX::Session::registerSession;
QUICKFIX_VIEWS_EXCEPTION(FIX::Session::registerSession,
                         if (int may = QuickfixTransportViews::mayRegister(*arg1); may <= 0) return may == 0;)
%typemap(ret, noblock=1) FIX::Log *getLog {
  if ($1 && $result && !dynamic_cast<Swig::Director *>($1)) {
    int kept = QuickfixTransportViews::registerView($result, $1, false);
    if (kept <= 0) {
      Py_DECREF($result);
      $result = kept < 0 ? NULL : SWIG_Py_Void();
    }
  }
}
// The transports' constructors and destructors. BEFORE runs with the GIL, and what it declares is destroyed with
// it: after $action, or as $action's exception leaves, once $action has taken the GIL back. A constructor's result
// is the wrapper's, which $action sets.
%define QUICKFIX_TRANSPORT_VIEWS(Class, Name)
QUICKFIX_VIEWS_EXCEPTION(Class::Name, QuickfixTransportViews::Construction<Class> construction(result);)
QUICKFIX_VIEWS_EXCEPTION(Class::~Name, QuickfixTransportViews::Teardown<Class> teardown(*arg1);)
%enddef
QUICKFIX_TRANSPORT_VIEWS(FIX::SocketInitiator, SocketInitiator)
QUICKFIX_TRANSPORT_VIEWS(FIX::SocketAcceptor, SocketAcceptor)
QUICKFIX_TRANSPORT_VIEWS(FIX::ThreadedSocketInitiator, ThreadedSocketInitiator)
QUICKFIX_TRANSPORT_VIEWS(FIX::ThreadedSocketAcceptor, ThreadedSocketAcceptor)
QUICKFIX_TRANSPORT_VIEWS(FIX::SSLSocketInitiator, SSLSocketInitiator)
QUICKFIX_TRANSPORT_VIEWS(FIX::SSLSocketAcceptor, SSLSocketAcceptor)
QUICKFIX_TRANSPORT_VIEWS(FIX::ThreadedSSLSocketInitiator, ThreadedSSLSocketInitiator)
QUICKFIX_TRANSPORT_VIEWS(FIX::ThreadedSSLSocketAcceptor, ThreadedSSLSocketAcceptor)

// #207/#214: a public close() deletes a transport now, but it must not delete one while another thread is still
// inside its block() or poll() -- that would free the transport under the running call's own stack. block()'s and
// poll()'s with-GIL hook (the QUICKFIX_VIEWS_EXCEPTION mechanism above, run before $action takes the GIL away)
// registers the transport here for the duration of the call, keyed by its FIX::Acceptor/FIX::Initiator subobject --
// the same pointer the destroy helper computes -- and the helper reports it still running, touching nothing, while
// it is registered. Both the hook's insert and the helper's check hold the GIL, so the GIL orders them: no thread
// can enter block() or poll() between the helper reading the registry and its clearing of the proxy. A leaked map,
// never destroyed, so no static destructor races a transport still running at exit.
%{
#include <map>
#include <set>
// The process that runs a transport owns it (#337; ../quickfix.i).
namespace QuickfixPins
{
template <class Transport> void own(const Transport *transport, bool polled);
}
namespace QuickfixBlocking
{
// A count, not a set: block() and poll() both register a transport here while they run (below), and a poll()
// during a block(), or two poll()s, can register one transport at once -- a set would drop it when the first
// ended (#214).
inline std::map<const void *, int> &registry()
{
  static std::map<const void *, int> *blocking = new std::map<const void *, int>;
  return *blocking;
}
inline bool isBlocking(const void *transport) { return transport && registry().count(transport) != 0; }
// The transport whose block(), poll() or start() this thread is inside, through the binding (#263). The engine marks
// that thread as the transport's own while the call lasts (FIX::TransportThread), as it marks the threads it makes;
// this tells them apart: the caller's thread leaves the transport once the call returns, the engine's run on.
inline const void *&calling()
{
  static thread_local const void *transport = nullptr;
  return transport;
}
inline bool isCalling(const void *transport) { return transport && calling() == transport; }
class Guard
{
public:
  template <class Transport>
  explicit Guard(const Transport *transport, bool polled = false) : m_transport(transport), m_previous(calling())
  {
    if (m_transport)
    {
      QuickfixPins::own(transport, polled);
      ++registry()[m_transport];
      calling() = m_transport;
    }
  }
  ~Guard()
  {
    if (!m_transport)
      return;
    calling() = m_previous;
    if (--registry()[m_transport] <= 0)
      registry().erase(m_transport);
  }
  Guard(const Guard &) = delete;
  Guard &operator=(const Guard &) = delete;

private:
  const void *m_transport;
  const void *m_previous;
};
}
%}
QUICKFIX_VIEWS_EXCEPTION(FIX::Acceptor::block, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Acceptor *>(arg1));)
QUICKFIX_VIEWS_EXCEPTION(FIX::Initiator::block, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Initiator *>(arg1));)
// poll() drives one reactor pass with the GIL released, like block(), so it is registered the same way (#214):
// the Guard runs before $action takes the GIL away, so close() and the GC finalizer, which the destroy helper
// gates on isBlocking, do not free the transport while a poll() -- or a callback it is delivering -- runs.
QUICKFIX_VIEWS_EXCEPTION(FIX::Acceptor::poll, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Acceptor *>(arg1), true);)
QUICKFIX_VIEWS_EXCEPTION(FIX::Initiator::poll, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Initiator *>(arg1), true);)
// A start() after a poll()-path stop finishes that stop on the caller's thread before it starts (#222 for an
// acceptor, #221 for an initiator): up to 5 s of reactor passes, delivering callbacks. Registered the same way, so
// close() on another thread waits for it rather than free the transport under them.
QUICKFIX_VIEWS_EXCEPTION(FIX::Acceptor::start, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Acceptor *>(arg1));)
QUICKFIX_VIEWS_EXCEPTION(FIX::Initiator::start, QuickfixBlocking::Guard _qfBlockGuard(static_cast<FIX::Initiator *>(arg1));)
// In a forked process stop() passes over a transport of the program's, whose connections it would shut down (#337).
QUICKFIX_VIEWS_EXCEPTION(FIX::Acceptor::stop, if (QuickfixPins::inherited(arg1)) return true;)
QUICKFIX_VIEWS_EXCEPTION(FIX::Initiator::stop, if (QuickfixPins::inherited(arg1)) return true;)
// A transport left running between calls is pinned (#241; QuickfixRunning, below): by the start() that started it, the
// block() that returned with it running -- a threaded acceptor's, which returns once its listeners are started (#263)
// -- or the poll() that initialized a threaded initiator, and released by the stop() that stopped it. pythonappend
// runs only once the call has returned, not when it raises, so a refused call leaves the pin as it was. A threaded
// initiator's poll() always returns false -- its sessions run on threads of their own, which a poll() only starts again
// for a session that is down (#280), and each poll() that leaves it running pins it -- and a reactor initiator's
// returns true while it runs, so only a false return is checked: a poll loop's own calls cost nothing more. A stop()
// made on one of the threads the engine runs the transport on pins it first, before the engine call (#263;
// _quickfixPinOwn, below).
%feature("pythonappend") FIX::Acceptor::start %{_quickfixPin(self, False)%}
%feature("pythonappend") FIX::Initiator::start %{_quickfixPin(self, False)%}
%feature("pythonappend") FIX::Acceptor::block %{_quickfixPin(self, False)%}
%feature("pythonappend") FIX::Initiator::block %{_quickfixPin(self, False)%}
%feature("pythonappend") FIX::Initiator::poll %{if not val: _quickfixPin(self, True)%}
%feature("pythonprepend") FIX::Acceptor::stop %{_quickfixPinOwn(self)%}
%feature("pythonprepend") FIX::Initiator::stop %{_quickfixPinOwn(self)%}
%feature("pythonappend") FIX::Acceptor::stop %{_quickfixUnpin(self)%}
%feature("pythonappend") FIX::Initiator::stop %{_quickfixUnpin(self)%}

// A script LogFactory's Log (#205): create keeps it on the factory (so the GC does not free one the engine still
// uses), and destroy is handed the object create returned, not a fresh proxy, so a factory can match it to what it
// kept. Only LogFactory::create returns a FIX::Log * from a director, and only LogFactory::destroy takes one in; the
// directorout is SWIG's own SWIGTYPE * directorout (typemaps/swigtype.swg) with the keep appended -- it disowns the
// proxy and records, keyed by the C++ Log, the ownership it took, so the directorin can give it back (#213).
%typemap(directorout,noblock=1,warning=SWIGWARN_TYPEMAP_DIRECTOROUT_PTR_MSG)
  FIX::Log *(void *swig_argp, int swig_res, swig_owntype own) {
  swig_res = SWIG_ConvertPtrAndOwn($input, &swig_argp, $descriptor, %convertptr_flags | SWIG_POINTER_DISOWN, &own);
  if (!SWIG_IsOK(swig_res)) {
    %dirout_fail(swig_res,"$type");
  }
  $result = %reinterpret_cast(swig_argp, $ltype);
  swig_acquire_ownership_obj(%as_voidptr($result), own /* & TODO: SWIG_POINTER_OWN */);
  keepLog(swig_get_self(), %as_voidptr($result), $input);
}
// On the release that drops the keep, give the proxy back the ownership create disowned, with SWIG's own inverse, so
// collecting it deletes the C++ director that the engine is now done with (#213). swig_release_ownership returns what
// create recorded -- 0 for a borrowed Log a delegating factory never owned, which SWIG_Python_AcquirePtr leaves
// alone, so nothing is double-freed.
%typemap(directorin) FIX::Log * {
  int swig_dropped = 0;
  $input = releaseLog(swig_get_self(), %as_voidptr($1), &swig_dropped);
  if (!$input) {
    $input = SWIG_NewPointerObj(%as_voidptr($1), $descriptor, 0);
  } else if (swig_dropped) {
    SWIG_AcquirePtr($input, swig_release_ownership(%as_voidptr($1)));
  }
}

%include ../quickfix.i

// The group views handed out (#196; ../quickfix.i): each view's `this` object, by the address of its group. The
// registry holds a reference to it, as the view's proxy does, so the object of a view nothing else holds has a
// count of 1, and a prune drops it: at a registration once the registry has doubled since the last prune, and once
// calls that end nothing outnumber its objects. A view that is ended loses its pointer, and the null-proxy check
// above raises for it from then on. Nothing here runs Python code or releases the GIL, which guards it all: the
// calls' hooks and the registration run with it. A view never owns its group, and is made not to before its object
// is dropped, so dropping one runs no destructor.
%{
#include <unordered_map>
namespace QuickfixViews
{
static std::unordered_map<const void *, std::vector<PyObject *>> s_views;
static size_t s_entries = 0;
static size_t s_idle = 0;
static size_t s_pruneAt = 64;

static void drop(PyObject *object)
{
  reinterpret_cast<SwigPyObject *>(object)->own = 0;
  Py_DECREF(object);
  --s_entries;
}

static void prune()
{
  for (auto views = s_views.begin(); views != s_views.end();)
  {
    std::vector<PyObject *> &objects = views->second;
    for (size_t i = 0; i < objects.size();)
    {
      if (Py_REFCNT(objects[i]) == 1)
      {
        drop(objects[i]);
        objects[i] = objects.back();
        objects.pop_back();
      }
      else
      {
        ++i;
      }
    }
    views = objects.empty() ? s_views.erase(views) : std::next(views);
  }
  s_idle = 0;
}

// From a wrapper's ret typemap, outside the exception translation, so nothing may escape. False, with a Python
// exception set, if view could not be registered.
bool registerView(PyObject *view, const void *address)
{
  PyObject *object = reinterpret_cast<PyObject *>(SWIG_Python_GetSwigThis(view));
  if (!object)
  {
    PyErr_SetString(PyExc_RuntimeError, "a group view could not be registered");
    return false;
  }
  try
  {
    s_views[address].push_back(object);
  }
  catch (...)
  {
    PyErr_NoMemory();
    return false;
  }
  Py_INCREF(object);
  if (++s_entries >= s_pruneAt)
  {
    prune();
    s_pruneAt = std::max<size_t>(64, 2 * s_entries);
  }
  return true;
}

bool anyGroupViews() { return !s_views.empty(); }

void endViews(const Addresses &addresses)
{
  bool ended = false;
  for (const void *address : addresses)
  {
    auto views = s_views.find(address);
    if (views == s_views.end())
      continue;
    for (PyObject *object : views->second)
    {
      reinterpret_cast<SwigPyObject *>(object)->ptr = 0;
      drop(object);
    }
    s_views.erase(views);
    ended = true;
  }
  if (ended)
    s_idle = 0;
  else if (++s_idle >= s_entries)
    prune();
}
}
%}
// For the tests: fix._viewCount() is how many group views are registered and still held. With the GIL, like the
// rest of the registry: a prune can free objects.
%rename(_viewCount) quickfixTestViewCount;
%nothread quickfixTestViewCount;
%inline %{
size_t quickfixTestViewCount()
{
  QuickfixViews::prune();
  return QuickfixViews::s_entries;
}
%}

// The views of a transport's sessions and log handed out (#197; ../quickfix.i): each view's `this` object, by the
// address of what it views, held and pruned as the group views' are above, and whether that is a session. A map of
// their own, walked only when a transport is destroyed or its constructor throws. With the GIL throughout.
//
// A lookup finds its session without the GIL, so before its view is registered another thread can delete the
// transport, or a constructor on another thread can throw and free the session it was making. Those walks then miss
// the view, which once stayed live over a freed session (GHSA-pj86-5g8j-376h). So a view is handed out only of what
// is made, as what it is: a session's view of the sessions (s_madeSessions), and a log's of the logs (s_madeLogs), of
// the transports whose constructors have returned, until a Teardown takes them out, before the transport's destructor
// runs. Python makes a session only in a transport's constructor, and frees one only in a transport's destructor or
// in a constructor that throws, so what is made stays there until a Teardown's first end, which ends its views. Two
// threads are let off: the one a Teardown runs on keeps its views of what only its own Teardowns will free
// (s_markings), since the destructor's own callbacks run on it, and the Teardown's second end ends them; and one
// inside a transport's constructor keeps its views of the sessions that onCreate has told the script of on it while
// that constructor runs (t_told), since onCreate runs on it before its sessions are made, and Construction ends them
// if the constructor throws. Session.registerSession registers only a session a lookup would hand out there and then
// (mayRegister).
%{
#include <string_view>
#include <thread>
namespace QuickfixTransportViews
{
struct Views
{
  std::vector<PyObject *> objects;
  bool session = false;
};
typedef std::unordered_map<const void *, Views> Map;
static Map s_views;
static size_t s_entries = 0;
static size_t s_pruneAt = 64;

// What is made, counted: the sessions, and the transports' own logs.
typedef std::unordered_map<const void *, size_t> Made;
static Made s_madeSessions;
static Made s_madeLogs;
// What a Teardown under way will free, sorted, and its thread.
struct Marking
{
  std::thread::id thread;
  Addresses addresses;
};
static std::vector<const Marking *> s_markings;
// How many transport constructors this thread is inside, and the sessions onCreate has told the script of on it while
// they run, which Construction forgets as each ends.
static thread_local int t_constructing = 0;
static thread_local std::vector<const void *> t_told;
// For the tests (fix._beforeNextKeep): called once, by the next registration of a view, before it decides.
static PyObject *s_beforeNextKeep = nullptr;

// Whether a director method is onCreate, by its name (the SessionID directorin in ../quickfix.i).
constexpr bool isOnCreate(std::string_view method) { return method == "onCreate"; }

// With the GIL, on the thread whose onCreate is about to tell the script of the session id names, which the registry
// holds from before onCreate (Session.cpp): recorded while a constructor runs on this thread. One that cannot be
// recorded is not handed out to this thread by mayKeep, which is the safe way to be wrong. Nothing may escape: it runs
// inside the session's constructor.
inline void told(const FIX::SessionID &id)
{
  if (t_constructing == 0)
    return;
  try
  {
    if (const FIX::Session *session = FIX::Session::lookupSession(id))
      t_told.push_back(session);
  }
  catch (...)
  {
  }
}

// The transport's own log, which addressesOf gives last.
template <typename Transport> Addresses logOf(Transport &transport) { return Addresses(1, transport.getLog()); }

static void make(Made &made, const Addresses &addresses)
{
  for (const void *address : addresses)
    if (address)
      ++made[address];
}

static void unmake(Made &made, const Addresses &addresses)
{
  for (const void *address : addresses)
  {
    auto entry = made.find(address);
    if (entry != made.end() && --entry->second == 0)
      made.erase(entry);
  }
}

// Whether a view of address may be handed out on this thread now (above), as a session's or as a transport log's: 1
// or 0, or -1, with a Python exception set, if that could not be found out.
static int mayKeep(const void *address, bool session)
{
  bool marked = false;
  for (const Marking *marking : s_markings)
    if (std::binary_search(marking->addresses.begin(), marking->addresses.end(), address))
    {
      if (marking->thread != std::this_thread::get_id())
        return 0;
      marked = true;
    }
  const Made &made = session ? s_madeSessions : s_madeLogs;
  if (marked || made.find(address) != made.end())
    return 1;
  if (t_constructing == 0 || !session || std::find(t_told.begin(), t_told.end(), address) == t_told.end())
    return 0;
  try
  {
    Addresses live = liveSessions();
    return std::binary_search(live.begin(), live.end(), address) ? 1 : 0;
  }
  catch (...)
  {
    PyErr_NoMemory();
    return -1;
  }
}

static void drop(PyObject *object)
{
  reinterpret_cast<SwigPyObject *>(object)->own = 0;
  Py_DECREF(object);
  --s_entries;
}

static void prune()
{
  for (auto views = s_views.begin(); views != s_views.end();)
  {
    std::vector<PyObject *> &objects = views->second.objects;
    for (size_t i = 0; i < objects.size();)
    {
      if (Py_REFCNT(objects[i]) == 1)
      {
        drop(objects[i]);
        objects[i] = objects.back();
        objects.pop_back();
      }
      else
      {
        ++i;
      }
    }
    views = objects.empty() ? s_views.erase(views) : std::next(views);
  }
}

// From a wrapper's ret typemap, outside the exception translation, so nothing may escape. 1 if view was registered,
// or is not a view (a proxy that owns its object); 0 if it may not be handed out (mayKeep); -1, with a Python
// exception set, if it could not be registered.
int registerView(PyObject *view, const void *address, bool session)
{
  if (PyObject *hook = s_beforeNextKeep)
  {
    s_beforeNextKeep = nullptr;
    PyObject *returned = PyObject_CallNoArgs(hook);
    Py_DECREF(hook);
    if (!returned)
      return -1;
    Py_DECREF(returned);
  }
  SwigPyObject *proxy = SWIG_Python_GetSwigThis(view);
  if (!proxy)
  {
    PyErr_SetString(PyExc_RuntimeError, "a transport's view could not be registered");
    return -1;
  }
  if (proxy->own)
    return 1;
  int keep = mayKeep(address, session);
  if (keep <= 0)
    return keep;
  try
  {
    Views &views = s_views[address];
    views.objects.push_back(reinterpret_cast<PyObject *>(proxy));
    views.session = views.session || session;
  }
  catch (...)
  {
    PyErr_NoMemory();
    return -1;
  }
  Py_INCREF(reinterpret_cast<PyObject *>(proxy));
  if (++s_entries >= s_pruneAt)
  {
    prune();
    s_pruneAt = std::max<size_t>(64, 2 * s_entries);
  }
  return 1;
}

// Ends the views in views, and erases them: the entry after.
static Map::iterator endAt(Map::iterator views)
{
  for (PyObject *object : views->second.objects)
  {
    reinterpret_cast<SwigPyObject *>(object)->ptr = 0;
    drop(object);
  }
  return s_views.erase(views);
}

static void endViews(const Addresses &addresses)
{
  for (const void *address : addresses)
  {
    auto views = s_views.find(address);
    if (views != s_views.end())
      endAt(views);
  }
}

// A transport's destructor: what it frees is taken out of what is made, and marked as this thread's, before it runs;
// and its views are ended then, and again after, since a script's store or log factory runs inside it and can hand
// out a view of a session it has yet to free.
template <typename Transport> class Teardown
{
public:
  explicit Teardown(Transport &transport) : m_sessions(sessionsOf(transport)), m_log(logOf(transport))
  {
    m_marking.thread = std::this_thread::get_id();
    m_marking.addresses = addressesOf(transport);
    std::sort(m_marking.addresses.begin(), m_marking.addresses.end());
    // The last step that can throw, so one that does leaves everything as it was.
    s_markings.push_back(&m_marking);
    unmake(s_madeSessions, m_sessions);
    unmake(s_madeLogs, m_log);
    endViews(m_marking.addresses);
  }
  ~Teardown()
  {
    endViews(m_marking.addresses);
    auto marking = std::find(s_markings.begin(), s_markings.end(), &m_marking);
    if (marking != s_markings.end())
      s_markings.erase(marking);
  }
  Teardown(const Teardown &) = delete;
  Teardown &operator=(const Teardown &) = delete;

private:
  Addresses m_sessions;
  Addresses m_log;
  Marking m_marking;
};

// A transport's constructor, which sets result: one that returns has made what the transport has. One that throws
// has freed the sessions it made, so as its exception leaves, the views of sessions that no longer exist are ended.
template <typename Transport> class Construction
{
public:
  explicit Construction(Transport *const &result)
      : m_result(result), m_exceptions(std::uncaught_exceptions()), m_told(t_told.size())
  {
    ++t_constructing;
  }
  ~Construction()
  {
    // What its constructor's onCreate was told of is forgotten, and everything once no constructor runs on this thread.
    if (--t_constructing == 0)
      t_told.clear();
    else if (m_told < t_told.size())
      t_told.resize(m_told);
    if (std::uncaught_exceptions() <= m_exceptions)
    {
      try
      {
        if (m_result)
        {
          make(s_madeSessions, sessionsOf(*m_result));
          make(s_madeLogs, logOf(*m_result));
        }
      }
      catch (...)
      {
      }
      return;
    }
    if (s_views.empty())
      return;
    try
    {
      Addresses live = liveSessions();
      for (auto views = s_views.begin(); views != s_views.end();)
        views = views->second.session && !std::binary_search(live.begin(), live.end(), views->first) ? endAt(views)
                                                                                                    : std::next(views);
    }
    catch (...)
    {
    }
  }
  Construction(const Construction &) = delete;
  Construction &operator=(const Construction &) = delete;

private:
  Transport *const &m_result;
  int m_exceptions;
  size_t m_told;
};

// Whether Session.registerSession may register the session id names, on this thread now: only one a lookup would
// hand out (mayKeep), since C++ would keep the registration of one whose view is refused, and an unregister goes by
// SessionID, which can name another session by then. 1 or 0, or -1, with a Python exception set. With the GIL, which
// the registration holds too (%nothread), so nothing mayKeep goes by changes in between.
inline int mayRegister(const FIX::SessionID &id)
{
  const FIX::Session *session = nullptr;
  try
  {
    session = FIX::Session::lookupSession(id);
  }
  catch (...)
  {
    PyErr_NoMemory();
    return -1;
  }
  return session ? mayKeep(session, true) : 0;
}
}
%}
// For the tests: fix._transportViewCount() is how many views of transports are registered and still held;
// fix._madeCount() how many sessions and logs are made; fix._markedCount() how many addresses the Teardowns under way
// have marked; fix._toldCount() how many sessions onCreate has told the script of on this thread while its
// constructors run; and fix._mayKeep(view, session) whether a view of what view views may be handed out on this
// thread now, as a session's or as a transport log's (QuickfixTransportViews). It keeps nothing. And
// fix._beforeNextKeep(fn) has fn called once, with the GIL, by the next registration of such a view, after what it
// views was found and before it is kept or refused (None cancels it).
%rename(_transportViewCount) quickfixTestTransportViewCount;
%nothread quickfixTestTransportViewCount;
%rename(_madeCount) quickfixTestMadeCount;
%nothread quickfixTestMadeCount;
%rename(_markedCount) quickfixTestMarkedCount;
%nothread quickfixTestMarkedCount;
%rename(_toldCount) quickfixTestToldCount;
%nothread quickfixTestToldCount;
%rename(_mayKeep) quickfixTestMayKeep;
%nothread quickfixTestMayKeep;
%rename(_beforeNextKeep) quickfixTestBeforeNextKeep;
%nothread quickfixTestBeforeNextKeep;
%inline %{
size_t quickfixTestTransportViewCount()
{
  QuickfixTransportViews::prune();
  return QuickfixTransportViews::s_entries;
}
size_t quickfixTestMadeCount()
{
  return QuickfixTransportViews::s_madeSessions.size() + QuickfixTransportViews::s_madeLogs.size();
}
size_t quickfixTestMarkedCount()
{
  size_t marked = 0;
  for (const QuickfixTransportViews::Marking *marking : QuickfixTransportViews::s_markings)
    marked += marking->addresses.size();
  return marked;
}
size_t quickfixTestToldCount()
{
  return QuickfixTransportViews::t_told.size();
}
PyObject *quickfixTestMayKeep(PyObject *view, bool session)
{
  SwigPyObject *proxy = SWIG_Python_GetSwigThis(view);
  if (!proxy)
  {
    PyErr_SetString(PyExc_TypeError, "not a view");
    return NULL;
  }
  int keep = QuickfixTransportViews::mayKeep(proxy->ptr, session);
  return keep < 0 ? NULL : PyBool_FromLong(keep);
}
void quickfixTestBeforeNextKeep(PyObject *hook)
{
  PyObject *previous = QuickfixTransportViews::s_beforeNextKeep;
  QuickfixTransportViews::s_beforeNextKeep = nullptr;
  if (hook != Py_None)
  {
    Py_INCREF(hook);
    QuickfixTransportViews::s_beforeNextKeep = hook;
  }
  Py_XDECREF(previous);
}
%}

// #207: close() refuses from inside any callback, on any thread. A callback that closes its own transport would
// delete it under its own stack -- a toApp reached through Session.sendToTarget runs on the script's own calling
// thread, which no thread-identity check catches, as the Ruby half proved under ASan. A per-thread depth counter,
// bumped by an RAII guard that src/python/swig.sh injects at the top of every SwigDirector upcall: the director
// dispatch is Python's single callback chokepoint, as withGvl is Ruby's. The guard's destructor runs on every path
// out of an upcall -- a normal return, the C++ throw throwToEngine makes for a FIX exception the engine expects
// (DoNotSend and the rest), and the stack unwinding -- so the count cannot stick and leave close() refusing for
// ever on that thread. exitOnCallbackError() _exit()s for any other exception, ending the process, so a decrement
// missed there is moot. The rule is stop()'s rule: no close() of any transport from inside any callback.
%{
namespace QuickfixInCallback
{
thread_local int t_depth = 0;
class Guard
{
public:
  Guard() { ++t_depth; }
  ~Guard() { --t_depth; }
  Guard(const Guard &) = delete;
  Guard &operator=(const Guard &) = delete;
};
}
%}
%nothread quickfixInCallback;
%rename(_inCallback) quickfixInCallback;
%inline %{
bool quickfixInCallback() { return QuickfixInCallback::t_depth > 0; }
%}

// #241: a transport start() has started runs engine threads that use it until a stop() joins them -- its reactor
// thread, or a threaded transport's own and its connections' -- and so does a threaded initiator a poll() has
// initialized, whose connection threads run between polls. Python held such a transport only through the program's
// references, so when the last went, dropped or released at exit, Acceptor.__del__ or SWIG's delete freed it under
// those threads. While it runs between calls, a transport is pinned here: a strong reference to its proxy, keyed like
// QuickfixBlocking, so neither can free it. The start() that leaves it running pins it, as does a block() that does --
// a threaded acceptor's (#263) -- and a threaded initiator's poll(), and the stop() that leaves it stopped releases it
// -- but not a stop() made on one of the transport's own threads, in a callback, which cannot have joined the thread it
// runs on; a stop() made elsewhere then releases it. Such a stop() pins the transport itself if nothing has, as when
// block() runs a threaded initiator, whose block() returns once it is stopped while the callback runs on (#263). Both
// steps read isStopped() under the GIL, which every access here holds, so a stop() whose release lands after another
// thread has started the transport again leaves it pinned, and a start() that a stop() has already undone pins nothing.
// close() stops a transport before it destroys it, and the destroy helper refuses one still pinned. At exit,
// _quickfixStopRunning stops what is still pinned. A leaked map, never destroyed, so finalization cannot release a
// pinned transport under its threads.
%{
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>
namespace QuickfixRunning
{
inline std::map<const void *, PyObject *> &registry()
{
  static std::map<const void *, PyObject *> *running = new std::map<const void *, PyObject *>;
  return *running;
}
inline bool isPinned(const void *transport) { return transport && registry().count(transport) != 0; }

// The transport a proxy wraps, through the base both registries key it by: the pointer the engine marks its own
// threads with (FIX::TransportThread). Neither, for a closed proxy or something else.
struct Transport
{
  FIX::Acceptor *acceptor = nullptr;
  FIX::Initiator *initiator = nullptr;

  explicit Transport(PyObject *self)
  {
    void *argp = nullptr;
    if (self && SWIG_IsOK(SWIG_ConvertPtr(self, &argp, SWIGTYPE_p_FIX__Acceptor, 0)) && argp)
    {
      acceptor = static_cast<FIX::Acceptor *>(argp);
      return;
    }
    argp = nullptr;
    if (self && SWIG_IsOK(SWIG_ConvertPtr(self, &argp, SWIGTYPE_p_FIX__Initiator, 0)) && argp)
      initiator = static_cast<FIX::Initiator *>(argp);
  }
  const void *key() const
  {
    return acceptor ? static_cast<const void *>(acceptor) : static_cast<const void *>(initiator);
  }
  bool isStopped() const { return acceptor ? acceptor->isStopped() : initiator->isStopped(); }
  void stop() const
  {
    if (acceptor)
      acceptor->stop();
    else if (initiator)
      initiator->stop();
  }
  // A threaded initiator's first poll() connects each session on a thread of its own, which runs until stop(). A
  // threaded acceptor's poll() binds its listeners and starts no thread; a reactor transport's runs only in the call.
  bool threadsAfterPoll() const
  {
    return initiator && (dynamic_cast<FIX::ThreadedSocketInitiator *>(initiator) != nullptr ||
                         dynamic_cast<FIX::ThreadedSSLSocketInitiator *>(initiator) != nullptr);
  }
};
}
%}
%nothread _quickfixPin;
%nothread _quickfixPinOwn;
%nothread _quickfixUnpin;
%nothread _quickfixRunning;
%nothread _quickfixInherited;
%nothread _quickfixStopRunning;
%inline %{
// After start(), and after poll() (polled), which pins only a threaded initiator: pins the transport if it is running.
void _quickfixPin(PyObject *self, bool polled)
{
  QuickfixRunning::Transport transport(self);
  if (!transport.key() || (polled && !transport.threadsAfterPoll()) || transport.isStopped())
    return;
  if (QuickfixRunning::registry().emplace(transport.key(), self).second)
    Py_INCREF(self);
}
// Before stop(), on a thread the engine runs the transport on -- start()'s, or a threaded transport's accept or
// connection thread -- rather than the caller's of a block(), poll() or start() of it: pins the transport, running or
// not (#263). A stop() made there, in a callback, cannot join the thread it runs on, which runs on and uses the
// transport once the stop() returns (#255). A block() of it on another thread returns as soon as its loop sees the
// transport stopped, while this stop() may still be in the engine for seconds, joining another connection's thread that
// is busy in a callback; so the pin comes first, before any thread can see the transport stopped, and holds it
// whichever proxy of it this stop() was called through, and whether it returns or raises. The caller's thread is left
// out: a reactor transport's block() or poll() delivers its callbacks there, and once a stop() from one of them ends
// that call, nothing of the transport runs on -- pinned, it would be held until a stop(), close() or exit for nothing.
void _quickfixPinOwn(PyObject *self)
{
  QuickfixRunning::Transport transport(self);
  if (!transport.key() || !FIX::TransportThread::isOwnedBy(transport.key()) ||
      QuickfixBlocking::isCalling(transport.key()))
    return;
  if (QuickfixRunning::registry().emplace(transport.key(), self).second)
    Py_INCREF(self);
}
// After stop(): releases the pin if the transport is stopped, unless this is one of its own threads.
void _quickfixUnpin(PyObject *self)
{
  QuickfixRunning::Transport transport(self);
  if (!transport.key() || !transport.isStopped() || FIX::TransportThread::isOwnedBy(transport.key()))
    return;
  std::map<const void *, PyObject *>::iterator pinned = QuickfixRunning::registry().find(transport.key());
  if (pinned == QuickfixRunning::registry().end())
    return;
  PyObject *proxy = pinned->second;
  QuickfixRunning::registry().erase(pinned);
  Py_DECREF(proxy);
}
// Whether the transport is pinned now, for tests.
bool _quickfixRunning(PyObject *self) { return QuickfixRunning::isPinned(QuickfixRunning::Transport(self).key()); }
// Whether the transport is the program's, and this process was forked from it, for close() (#337).
bool _quickfixInherited(PyObject *self) { return QuickfixPins::inherited(QuickfixRunning::Transport(self).key()); }
// Stops every transport still pinned when the program ends, from the atexit hook below: before finalization, while
// the engine's threads can still take the GIL for the callbacks a stop() delivers. Each stop() runs on a thread of
// its own and this waits for them, with the GIL released, timeout seconds at most: a callback that never returns
// keeps its stop() from ever joining its thread, and would keep the program from ever ending (#240 is Ruby's case).
// Python refuses to start a thread from an atexit hook (3.12), so these are C++ threads; one that delivers a callback
// takes the GIL as an engine thread does. Every transport is left pinned and not destroyed, stopped or not, for the
// process to take with it, as Java's shutdown hook leaves them: a destroy would run destructors that call into the
// application during finalization. While its stop() runs, a transport is registered as blocking, so a close() on
// another thread waits for that stop() rather than free the transport under it; one still stopping when the time
// is up stays registered, with its proxy referenced, for good. A forked process leaves the program's transports alone
// (#337). Returns how many had not stopped.
int _quickfixStopRunning(double timeout)
{
  struct Stopping
  {
    std::mutex mutex;
    std::condition_variable done;
    std::vector<bool> stopped;
    size_t left = 0;
  };
  std::vector<std::pair<const void *, PyObject *>> pinned;
  for (const auto &running : QuickfixRunning::registry())
    if (!QuickfixPins::inherited(running.first))
      pinned.push_back(running);
  if (pinned.empty())
    return 0;
  std::shared_ptr<Stopping> stopping = std::make_shared<Stopping>();
  stopping->stopped.assign(pinned.size(), false);
  stopping->left = pinned.size();
  for (size_t i = 0; i < pinned.size(); ++i)
  {
    Py_INCREF(pinned[i].second);
    ++QuickfixBlocking::registry()[pinned[i].first];
    QuickfixRunning::Transport transport(pinned[i].second);
    try
    {
      std::thread(
          [stopping, transport, i]()
          {
            try
            {
              transport.stop();
            }
            catch (...)
            {
            }
            std::lock_guard<std::mutex> lock(stopping->mutex);
            stopping->stopped[i] = true;
            --stopping->left;
            stopping->done.notify_all();
          })
          .detach();
    }
    catch (const std::system_error &)
    {
      // No thread for it: it counts as not stopped.
    }
  }
  std::vector<bool> stopped;
  size_t left = 0;
  {
    SWIG_PYTHON_THREAD_BEGIN_ALLOW;
    {
      std::unique_lock<std::mutex> lock(stopping->mutex);
      // At most a day, so that the deadline stays within the clock's range.
      stopping->done.wait_for(lock, std::chrono::duration<double>(timeout > 0 ? std::min(timeout, 86400.0) : 0),
                              [&stopping]() { return stopping->left == 0; });
      stopped = stopping->stopped;
      left = stopping->left;
    }
    SWIG_PYTHON_THREAD_END_ALLOW;
  }
  for (size_t i = 0; i < pinned.size(); ++i)
  {
    if (!stopped[i])
      continue;
    std::map<const void *, int>::iterator blocking = QuickfixBlocking::registry().find(pinned[i].first);
    if (blocking != QuickfixBlocking::registry().end() && --blocking->second <= 0)
      QuickfixBlocking::registry().erase(blocking);
    Py_DECREF(pinned[i].second);
  }
  return static_cast<int>(left);
}
%}

// close()'s delete reproduces the generated transport delete wrapper (_wrap_delete_SocketAcceptorBase and its kin):
// it runs the destructor under QuickfixTransportViews::Teardown -- which ends the #197 session and log views, so a
// view taken earlier raises ReferenceError rather than reaching freed memory -- and releases the GIL around the
// delete itself (QuickfixPins::destroy: the C++ delete, then the factory references let go). It differs in two ways.
// It refuses, reporting the transport still running and leaving it owned by the GC, while block() holds it (above),
// or while it is pinned as running (#241, above).
// And it clears the proxy's pointer, not only its ownership (DISOWN clears only ownership), BEFORE the delete, so a
// method reaching the transport from another thread during the delete raises through the null-proxy typemap rather
// than racing it. The template is C++ only; the two wrapped functions pass the base's type. nothread: the proxy and
// views are read and written under the GIL, which the helper releases only around the delete.
%{
template <class Transport>
static int quickfixDestroyTransport(PyObject *self, swig_type_info *type)
{
  SwigPyObject *proxy = self ? SWIG_Python_GetSwigThis(self) : nullptr;
  if (!proxy || !proxy->ptr)
    return 0; // already closed, or never a transport proxy
  void *argp = nullptr;
  if (!SWIG_IsOK(SWIG_ConvertPtr(self, &argp, type, 0)) || !argp)
    return 0;
  Transport *transport = static_cast<Transport *>(argp);
  if (QuickfixBlocking::isBlocking(transport))
    return 1; // another thread is inside block(), poll() or start() -- leave the proxy owning it, for the GC
  if (QuickfixRunning::isPinned(transport))
    return 1; // running between calls, its threads not yet joined by a stop()
  proxy->ptr = 0;
  proxy->own = 0;
  QuickfixTransportViews::Teardown<Transport> teardown(*transport);
  {
    SWIG_PYTHON_THREAD_BEGIN_ALLOW;
    QuickfixPins::destroy(transport);
    SWIG_PYTHON_THREAD_END_ALLOW;
  }
  return 0;
}
%}
%nothread _quickfixDestroyAcceptor;
%nothread _quickfixDestroyInitiator;
%nothread _quickfixBlocking;
%inline %{
int _quickfixDestroyAcceptor(PyObject *self)
{
  return quickfixDestroyTransport<FIX::Acceptor>(self, SWIGTYPE_p_FIX__Acceptor);
}
int _quickfixDestroyInitiator(PyObject *self)
{
  return quickfixDestroyTransport<FIX::Initiator>(self, SWIGTYPE_p_FIX__Initiator);
}
// Whether another thread is inside this transport's block() now, by the same key the destroy helper uses. A Python
// program may call block() on a thread of its own -- start() uses the engine's own threads instead, which stop()
// joins, but is registered too while an acceptor's finishes a poll()-path stop (#222) -- and this reports while it
// runs, so close()'s wait loop and a test can see the destroy helper refuse.
// Tries the Acceptor base, then the Initiator base, so one helper serves both.
bool _quickfixBlocking(PyObject *self)
{
  void *argp = nullptr;
  if (SWIG_IsOK(SWIG_ConvertPtr(self, &argp, SWIGTYPE_p_FIX__Acceptor, 0)) && argp)
    return QuickfixBlocking::isBlocking(argp);
  argp = nullptr;
  if (SWIG_IsOK(SWIG_ConvertPtr(self, &argp, SWIGTYPE_p_FIX__Initiator, 0)) && argp)
    return QuickfixBlocking::isBlocking(argp);
  return false;
}
%}

%feature("director:except") FIX::Log::clear {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}
%feature("director:except") FIX::Log::backup {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}
%feature("director:except") FIX::Log::onIncoming {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}
%feature("director:except") FIX::Log::onOutgoing {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}
%feature("director:except") FIX::Log::onEvent {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}

%feature("director:except") FIX::LogFactory::create {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}
%feature("director:except") FIX::LogFactory::destroy {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}



%feature("director:except") FIX::Application::onCreate {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}

%feature("director:except") FIX::Application::onLogon {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}

%feature("director:except") FIX::Application::onLogout {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}

%feature("director:except") FIX::Application::toAdmin {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    PyErr_Restore( ptype, pvalue, ptraceback );
    exitOnCallbackError();
  }
}

%feature("director:except") FIX::Application::toApp {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    void *result;

    if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__DoNotSend, 0 ) != -1 ) {
      throwToEngine<FIX::DoNotSend>( result, ptype, pvalue, ptraceback );
    } else {
      PyErr_Restore( ptype, pvalue, ptraceback );
      exitOnCallbackError();
    }
  }
}

%feature("director:except") FIX::Application::fromAdmin {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    void *result;

    if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__FieldNotFound, 0 ) != -1 ) {
      throwToEngine<FIX::FieldNotFound>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__IncorrectDataFormat, 0 ) != -1 ) {
      throwToEngine<FIX::IncorrectDataFormat>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__IncorrectTagValue, 0 ) != -1 ) {
      throwToEngine<FIX::IncorrectTagValue>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__RejectLogon, 0 ) != -1 ) {
      throwToEngine<FIX::RejectLogon>( result, ptype, pvalue, ptraceback );
    } else {
      PyErr_Restore( ptype, pvalue, ptraceback );
      exitOnCallbackError();
    }
  }
}

%feature("director:except") FIX::Application::fromApp {
  if( $error != NULL ) {
    PyObject *ptype, *pvalue, *ptraceback;
    PyErr_Fetch( &ptype, &pvalue, &ptraceback );
    void *result;

    if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__FieldNotFound, 0 ) != -1 ) {
      throwToEngine<FIX::FieldNotFound>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__IncorrectDataFormat, 0 ) != -1 ) {
      throwToEngine<FIX::IncorrectDataFormat>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__IncorrectTagValue, 0 ) != -1 ) {
      throwToEngine<FIX::IncorrectTagValue>( result, ptype, pvalue, ptraceback );
    } else if( SWIG_ConvertPtr(pvalue, &result, SWIGTYPE_p_FIX__UnsupportedMessageType, 0 ) != -1 ) {
      throwToEngine<FIX::UnsupportedMessageType>( result, ptype, pvalue, ptraceback );
    } else {
      PyErr_Restore( ptype, pvalue, ptraceback );
      exitOnCallbackError();
    }
  }
}

%pythoncode %{
class SocketInitiator(SocketInitiatorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      SocketInitiatorBase.__init__(self, application, storeFactory, settings)
    else:
      SocketInitiatorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

class SocketAcceptor(SocketAcceptorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      SocketAcceptorBase.__init__(self, application, storeFactory, settings)
    else:
      SocketAcceptorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

class ThreadedSocketInitiator(ThreadedSocketInitiatorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      ThreadedSocketInitiatorBase.__init__(self, application, storeFactory, settings)
    else:
      ThreadedSocketInitiatorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

class ThreadedSocketAcceptor(ThreadedSocketAcceptorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      ThreadedSocketAcceptorBase.__init__(self, application, storeFactory, settings)
    else:
      ThreadedSocketAcceptorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

#if (HAVE_SSL > 0)
class SSLSocketInitiator(SSLSocketInitiatorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      SSLSocketInitiatorBase.__init__(self, application, storeFactory, settings)
    else:
      SSLSocketInitiatorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

class SSLSocketAcceptor(SSLSocketAcceptorBase):
  application = 0
  storeFactory = 0
  setting = 0
  logFactory = 0

  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      SSLSocketAcceptorBase.__init__(self, application, storeFactory, settings)
    else:
      SSLSocketAcceptorBase.__init__(self, application, storeFactory, settings, logFactory)

    self.application = application
    self.storeFactory = storeFactory
    self.settings = settings
    self.logFactory = logFactory

class ThreadedSSLSocketInitiator(ThreadedSSLSocketInitiatorBase):
  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      ThreadedSSLSocketInitiatorBase.__init__(self, application, storeFactory, settings)
    else:
      ThreadedSSLSocketInitiatorBase.__init__(self, application, storeFactory, settings, logFactory)

class ThreadedSSLSocketAcceptor(ThreadedSSLSocketAcceptorBase):
  def __init__(self, application, storeFactory, settings, logFactory=None):
    if logFactory == None:
      ThreadedSSLSocketAcceptorBase.__init__(self, application, storeFactory, settings)
    else:
      ThreadedSSLSocketAcceptorBase.__init__(self, application, storeFactory, settings, logFactory)
#endif

# An initiator or acceptor holds C++ references to what it was made with. The classes above keep
# theirs, but the *Base classes SWIG generates kept nothing, so an argument written inline was freed
# when the constructor returned and the transport used freed memory (#110). Every transport class
# keeps its arguments, as quickfix_ruby.rb does for Ruby (#107). Kept on the transport, they still
# went in the same collection as it, in any order, and its destructor used its store and log
# factories (#201): those are pinned from C++ too, until the transport's C++ object is deleted.
def _keepArguments(cls):
  construct = cls.__init__
  def __init__(self, *args, **kwargs):
    construct(self, *args, **kwargs)
    self._quickfixArguments = (args, kwargs)
    self._quickfixCloseLock = _threading.RLock()
    self._quickfixClosed = False
    pin = _quickfixPinAcceptor if isinstance(self, Acceptor) else _quickfixPinInitiator
    pin(self, args[1] if len(args) > 1 else kwargs.get('storeFactory'),
        args[3] if len(args) > 3 else kwargs.get('logFactory'))
  cls.__init__ = __init__

def _transportClasses(base):
  for cls in base.__subclasses__():
    yield cls
    yield from _transportClasses(cls)

for _cls in set(_transportClasses(Initiator)) | set(_transportClasses(Acceptor)):
  _keepArguments(_cls)
del _cls

# SynchronizedApplication holds a C++ reference to the application it wraps but kept nothing referring to the
# script's object, so once the script dropped its own reference the application was freed and the next callback
# through the wrapper used freed memory (#208). Keep it on the wrapper's own object, as the transports keep theirs.
def _keepApplication(cls):
  construct = cls.__init__
  def __init__(self, app, *args, **kwargs):
    construct(self, app, *args, **kwargs)
    self._quickfixApplication = app
  cls.__init__ = __init__
_keepApplication(SynchronizedApplication)

# What a transport was made with is the script's own object, kept above. SWIG returned a second proxy of it that
# owned nothing, and kept nothing alive once the transport had gone (#197).
def _keptArgument(transport, index, name):
  args, kwargs = transport._quickfixArguments
  return args[index] if len(args) > index else kwargs[name]

for _cls in (Initiator, Acceptor):
  _cls.getApplication = lambda self: _keptArgument(self, 0, 'application')
  _cls.getMessageStoreFactory = lambda self: _keptArgument(self, 1, 'storeFactory')
del _cls

# close() ends a transport deterministically (#207). A script whose factory or application refers to its transport
# pins it (#201), so it and its sessions outlive every Python reference, freed only when the garbage collector
# collects the proxy. close() stops the transport and deletes it now: its sessions are unregistered (a later
# transport for the same SessionID then constructs), its factories are let go, and a method on it afterward raises
# ReferenceError rather than reaching freed memory. It refuses from inside a callback, on any thread -- a callback
# that closed its own transport would delete it under its own stack -- as stop() does; the refusal is before the
# lock, so a callback's close() raises at once rather than deadlocking a teardown that holds the lock (#111). A
# second close() is a no-op. A transport another thread is still inside block(), poll() or start() on is not
# deleted: close() stops it and waits, up to timeout seconds, for that call to return, and raises RuntimeError if it
# does not (#214, #222). Nor is one still running -- started again by another thread since close()'s stop() (#241):
# close() stops it again and waits the same way. In a process forked from the program that runs the transport it does
# nothing, and neither does stop(): the two share the transport's connections (#337).
import threading as _threading
import time as _time

def _quickfixClose(self, timeout=15.0):
  if _inCallback():
    raise RuntimeError('cannot close a transport from inside a callback')
  if _quickfixInherited(self):
    return
  with self._quickfixCloseLock:
    if self._quickfixClosed:
      return
    _destroy = _quickfixDestroyInitiator if isinstance(self, Initiator) else _quickfixDestroyAcceptor
    deadline = _time.monotonic() + timeout
    while True:
      try:
        self.stop()
      except ReferenceError:
        pass  # a reentrant call cleared this proxy during release; the destroy below then reports it already closed
      if _destroy(self) == 0:
        self._quickfixClosed = True
        return
      if _time.monotonic() >= deadline:
        raise RuntimeError('transport still running, or inside block(), poll() or start(), after %g s; not closed'
                           % timeout)
      _time.sleep(0.02)

Initiator.close = _quickfixClose
Acceptor.close = _quickfixClose

# ~Acceptor (reactor) and its SSL and threaded twins run onLogout for every session still logged on, up into the
# application (#204). A poll()-driven acceptor whose application refers back to it is an app<->transport cycle; the
# cyclic GC collects it, and tp_clear can free the application proxy before ~Acceptor runs, so that onLogout reaches
# freed memory (ASan: heap-use-after-free in FIX::Session::disconnect; a SEGV without it). PEP 442 runs this
# finalizer before any tp_clear, so tear the transport down here: its onLogout then reaches a live application, and
# the C++ object is gone before the proxies are cleared. nocycle shapes, which refcounting already tore down
# cleanly, simply run the destroy from here instead, once. The teardown is the internal destroy, not close():
# close() refuses inside a callback (#207), and a GC can fire this finalizer while an unrelated transport's callback
# is on the thread's stack, where close() would refuse and leave the crash. The internal destroy refuses only an
# active block() or a running transport -- neither of which is collectable, the call or the pin (#241) holding it --
# clears the proxy pointer before the delete (so the __swig_destroy__ that still follows is a no-op) and is
# idempotent, so a prior close() (_quickfixClosed) or a half-constructed proxy (no C++ pointer) makes it a no-op.
# _destroy is bound at definition so a finalizer running at interpreter exit, with the module globals part torn down,
# still finds it; try/except so it cannot raise there.
# Acceptors only: an initiator's destructor calls no onLogout, and a logged-on initiator can be dropped with none.
def _quickfixAcceptorDel(self, _destroy=_quickfixDestroyAcceptor):
  try:
    if getattr(self, '_quickfixClosed', False):
      return
    if _destroy(self) == 0:
      self._quickfixClosed = True
  except BaseException:
    pass

Acceptor.__del__ = _quickfixAcceptorDel

# A transport left running at exit -- started and never stopped, or a threaded initiator polled and never stopped --
# is stopped here, before finalization, while its threads can still call back into Python (#241). It is pinned until
# then (QuickfixRunning), so finalization never frees it under those threads. Registered at import, so it runs after
# any atexit hook a program registers once it has imported quickfix, which may still use its transports; Python runs
# atexit hooks only once every non-daemon thread has ended. Each stop() is the graceful one, which sends the Logout
# and waits for the peer's, as stop() does; the hook waits _quickfixExitStopTimeout seconds for them all at most, and
# reports any transport still stopping then -- one whose callback has not returned -- leaving it to the process.
import atexit as _atexit
import sys as _sys

_quickfixExitStopTimeout = 30.0

def _quickfixStopRunningAtExit():
  try:
    timeout = float(_quickfixExitStopTimeout)
    left = _quickfixStopRunning(timeout)
    if left:
      _sys.stderr.write('quickfix: %d running transport(s) still stopping at exit after %g s; left to the process\n'
                        % (left, timeout))
      _sys.stderr.flush()
  except BaseException:
    pass

_atexit.register(_quickfixStopRunningAtExit)
%}

%init %{
      quickfixCallbackViewsName = PyUnicode_InternFromString( "_quickfixCallbackViews" ); // #199
#ifndef _MSC_VER
      struct sigaction new_action, old_action;
      new_action.sa_handler = SIG_DFL;
      sigemptyset( &new_action.sa_mask );
      new_action.sa_flags = 0;
      sigaction( SIGINT, &new_action, &old_action );
#endif
%}

