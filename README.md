# QuickFIX (Hardened Fork)

[![License](https://img.shields.io/badge/license-AGPL--3.0-red.svg)](LICENSE)

A correctness-hardened fork of [QuickFIX](https://github.com/quickfix/quickfix), the open-source [FIX protocol](http://www.fixprotocol.org/) engine. Supports FIX 4.0 through 5.0 SP2, including FIXT 1.1.

## Versions

Releases are named `dudleylane-quickfix` and numbered from 1: the tag of 5.0.0 is `v5.0.0`, and its library is `libdudleylane-quickfix.so.5.0.0`. Until December 2026 the numbers were 18 higher and the library was `libquickfix` (#330). v5.0.0 was v23.0.0, v4.3.0 was v22.3.0 and v1.0.0 was v19.0.0; v18.0.0 and v18.0.1, from before 1.0.0, are v0.0.0 and v0.0.1. The twelve releases of that time are published again under the new names: each tag is the commit released then plus one that changes only names and numbers.

A program built against `libquickfix` goes on loading it, without any later fix, until it is built again. To see what a build is, look for `DUDLEYLANE_QUICKFIX_VERSION` in its `quickfix/QuickFIXVersion.h`. It is the version as one number, 50100 for 5.1.0. A header without it is from before the change, and `#if DUDLEYLANE_QUICKFIX_VERSION >= 50100` is false there, as it should be. Don't compare `QUICKFIX_VERSION_MAJOR`: it is up to 23 in those headers and not a number in the new ones.

A clone from before the change still has the old tags, and a tool that picks the highest one finds v23.0.0. `git fetch --prune --prune-tags origin` removes them, along with any other tag that is not on GitHub.

## Changes from upstream

This fork applies the following fixes and improvements over [quickfix/quickfix](https://github.com/quickfix/quickfix). It no longer merges from upstream (see [Upstream](#upstream)), so check a hand-ported upstream fix against this list: a port into a file changed here can quietly undo one of these changes.

### Thread safety
- **Mutex**: Replaced hand-rolled recursive lock (data race on `m_count`/`m_threadID`) with `PTHREAD_MUTEX_RECURSIVE`
- **Session::send()**: Added missing lock on `m_pResponder` read — fixes use-after-free on concurrent send + disconnect
- **Session::setResponder()**: Added missing lock on `m_pResponder` write — fixes race during connection establishment
- **Callbacks outside the session lock** (#73): `Session` holds no lock of its own while it calls `toApp`, `toAdmin` or `onLogout`, or while it consults the application about a retransmission, which it then sends in one piece. Upstream calls them under the session lock, so an application lock taken in a callback and held while sending deadlocks. `toApp` and `toAdmin` now run before the message is numbered and see no `MsgSeqNum`, except on a gap fill or a resent message. `SendingTime` is stamped before them too, so when two threads send at once the message numbered later can carry the earlier `SendingTime` (#75)
- **Session::s_mutex**: Replaced global `Mutex` with `std::shared_mutex` — concurrent session lookups no longer serialize under multi-session load. Fixed unprotected `getSessions()`
- **SessionState**: the flags and counters read and written from several threads (`m_enabled`, `m_receivedLogon`, `m_sentLogon`, `m_logonTimeout`, …) are `std::atomic` (`0852bc4a`)
- **Thread helpers** (`Utility.cpp`): the two-argument `thread_spawn` detaches the thread it starts, since it returns no id that anything could join (`f4c9c0c3`)
- **A transport's own `FileLog`** (GHSA-m7qg-3xj5-4q74, `5c4abfb9`): a threaded transport writes the log that its `LogFactory` returns without a session on every thread it has, and transports that share a `FileLogFactory` share that log, but `FileLog` takes no lock, so lines were lost or written into each other. The log that a `FileLogFactory` gives its transports now takes one in each call. A `LogFactory` of your own has to return one that expects calls on several threads at once
- **Session settings**: the run-time-settable members behind `setCheckLatency`, `setResetOnLogon` and the rest are `std::atomic`, and `SessionState`'s last-sent and last-received times are read and written under its mutex, since any thread may send or change a setting while the session's own thread reads them (GHSA-7hm8-h6g7-8vf3, `da37aab8`)
- **SocketMonitor owner thread**: `drop()` called from a thread other than the one blocking on the monitor only shuts the socket down, and the blocking thread drops it, so the socket sets are touched by one thread (`da37aab8`). Until #236 the reactor initiators' blocking thread did not: a session disconnected from another thread left its socket open and in the poll set, and the reactor spun a core reporting it
- **Threaded acceptor shutdown**: a connection accepted while the acceptor stops is closed rather than spawned after `onStop()`'s snapshot of its threads (`edacfa1e`)
- **Threaded transports stopped while starting** (#113): `start()` makes the accept or connection threads on a thread of its own, and `onStart` made them without checking for a `stop()` that had already taken the threads to join, so one could outlive the transport (a use after free) and an acceptor's listener stay bound. Each is now made only after a check under the lock that `onStop` takes them under, in all four threaded transports, and a threaded acceptor's `onStop` closes every listener and forgets them, where a restart used to make accept threads on old descriptor numbers and the next `stop()` close whatever had reused them
- **Ruby binding and the GVL** (#102): `Initiator#start` and `Acceptor#start` run the transport on a Ruby thread that, in upstream's wrapper, never released the GVL, so no other Ruby thread ran after `start` and SIGTERM went unanswered. The wrappers of `Session`, `Initiator` and `Acceptor` methods release it, as SWIG's `-threads` does for Python. So do the transports' constructors, whose sessions call `onCreate` through the application, `SynchronizedApplication`'s methods, and the delete that `close` and the exit hook make, whose destructor calls `onLogout` for each session still logged on. Each waits for that wrapper's mutex, which a threaded transport's connection thread holds while a callback that needs the GVL runs for it: holding the GVL, they hung the process (#239, #267). A transport the collector frees is still deleted holding it (#273). An `Application`, `LogFactory` or `Log` written in Ruby reaches the engine behind an adapter that takes it back for each callback. `Thread#kill` on a transport's thread, or the threads ending at exit, stops the transport. The threaded transports call back on threads Ruby did not create, which nothing can make Ruby threads, so their callbacks run on Ruby threads the binding starts for them, `quickfix callbacks`, while the engine's thread waits (#104). Callbacks from different connections may run at once, as they do in C++ and Python, a `Log`'s and a `LogFactory`'s as well as an `Application`'s; one `SynchronizedApplication` serving every threaded transport runs an `Application`'s callbacks one at a time, but not a `Log`'s, so state that `Log` callbacks share needs a `Mutex` of its own. The waiting thread keeps the engine's locks it holds -- a `SynchronizedApplication`'s, and the session's around a `Log` call -- so an engine call one of those callbacks makes, such as a reply sent from `fromApp`, runs on it, as in C++, and takes them again; made on the binding's thread, it waited for them and hung the process (#266). A callback may `stop` a transport, its own included, as in C++ and Python (#269): the stop runs on the engine thread waiting for the callback. On the callback's own transport it cannot log that thread's session out or join the thread: unforced, it returns once the engine has waited for that logout, 10 s, and on an acceptor up to 5 s more (#260, #261), and the transport is kept from the collector until a later `stop`, `close` or the exit hook joins that thread. Only a callback the binding runs without a thread of its own, when none can be made for it, still gets `ThreadError` from `stop`: there the stop would wait for engine threads whose callbacks queue behind that one, as every callback queued while one Ruby thread ran them all (#111). A method Ruby will not run without the GVL, because an interrupt is already pending on the calling thread, is not run holding it either, which could deadlock against a callback waiting for the GVL (#220, #228): the binding delivers the interrupt -- a `Thread#raise` or `Thread#kill` then leaves the method without the call made -- and tries the call again, and `block` and `stop` return to a Ruby loop that does the same (#219)
- **Ruby callback exceptions at any call depth** (GHSA-6c2x-x7qg-cgcx, `5c97c7cd`): SWIG's generated code counts the calls under way in each callback for the whole process, and when there was more than one it raised a callback's exception across the engine's C++ frames instead of handing it to the engine. That ended the Ruby thread that ran the callbacks, and a Logon the application had refused was accepted. `src/ruby/swig.sh` rewrites that code, so every such exception reaches the engine
- **A Ruby thread for each connection's callbacks** (GHSA-pf7j-4cr3-mqpg, `abaf318d`): from 4.1.0 to 4.3.0, one Ruby thread ran the callbacks of all threaded transports, one at a time, while the connection waiting for its callback held an engine lock. A callback that called the engine on another session could wait for that lock for good. Callbacks of different connections can now run at the same time, as in C++ and Python
- **A Ruby callback that cannot run does not count as one that returned** (#323): the Ruby binding skips a callback when the Ruby thread it would run on has ended. On a threaded transport that is so once the program has ended the binding's `quickfix callbacks` or `quickfix spawner` thread, and on a reactor once `Thread#kill` or an interrupt is ending the thread in `block()`, while the reactor goes on for up to five seconds with its sessions logged on. The session took each skipped callback for one that had returned: a Logon was accepted without `fromAdmin`, or sent without what `toAdmin` adds to it, an order was sent again without `toApp`, and an order that arrived was counted though `fromApp` had not seen it, so it was lost. Such a message is now neither taken nor sent, and a session whose `onLogon` was not called is not on: the session logs why and disconnects, as when its store fails, and the counterparty is asked for the message again at the next logon. A line on `stderr` names the thread that has ended. The other admin messages go on without the application, so a Logout is still answered. A transport made or run after the spawner has ended starts another, where its callbacks were never run. One made while Ruby ends its threads, at exit, does without: the spawner that a script's first transport started there kept the process from ever exiting (#334). A callback that a kill lands in still counts as finished.

### Memory safety
- **FieldMap copy assignment**: Copy-and-swap idiom for strong exception guarantee — fixes memory leak when copy throws mid-group
- **FieldMap copy constructor**: Direct member initialization instead of delegating to `operator=`
- **Parser**: Added `MAX_MESSAGE_SIZE` (8 MB) bound on `addToStream()` — prevents unbounded memory growth from malicious/malformed peers
- **Parser bound handled and linear**: every connection class catches the bound's `MessageParseError` and drops just that connection, and the parser neither rescans bytes that hold no `8=` nor restarts its length-header search from the front on each read (GHSA-gmqc-6vqm-j7w7, `548109ca`, `197692dc`, `6a6c9a78`, `ff1e0ac5`)
- **Message**: Bounds check on `RawDataLength`-computed iterator — prevents out-of-bounds read from corrupted data length fields
- **FileStoreTestCase**: Added missing `destroy()` call — fixes test fixture memory leak
- **`FieldBase` is not polymorphic** (`Field.h`): the virtual destructor was removed — nothing owned a `FieldBase *` — taking every field from 88 to 80 bytes and making the class standard-layout.
- **No per-field encoded-string cache** (`Field.h`): `m_data`, a `mutable std::string` holding `tag=value<SOH>`, was another 32 bytes and a data race waiting to happen — it was written from `const` methods. `appendTo()` writes the field straight into the caller's buffer instead, and `getLength()`/`getTotal()` compute from the tag and value rather than building the string to measure it. A field is 48 bytes `FIX_ASSERT_FIELD_LAYOUT` in the `DEFINE_*` macros is the guard that replaces UBSan's `vptr` check
- **`FieldRef<F>`** (`FieldMap.h`): `FIELD_GET_REF`, `FIELD_GET_PTR` and `getField<T>()` no longer cast the stored `FieldBase` to a derived field type — `FieldMap` slices on `addField`, so that cast was undefined behaviour. They now read the value through `F::valueOf`, which takes a `FieldBase`. This is what makes the sanitizer suite clean; see "Known baseline". Note the one change a compiler will not catch: `auto x = msg.getField<T>()` used to copy the field, and now copies a view that aliases the stored `FieldBase`, so it must not outlive the next `setString()` or `clear()` on that message — bind the value (`const std::string &`, `SEQNUM`) instead of the view when it needs to
- **Generated `getHeader()`/`getTrailer()`**: the per-version message classes no longer cast a `FIX::Header` or `FIX::Trailer` to a subclass it never was; typed get and set moved to `FieldMap` (`85f53b62`)
- **SocketServer under `poll()`**: `SocketAcceptor` and `SSLSocketAcceptor` free their `SocketServer` when driven through `poll()`, which never runs `onStart()` (`7383a9ef`)
- **`message_order` sized by its fields** (`MessageSorters.h`): a group, header, trailer or message order keeps upstream's array indexed by field number — the largest field number + 1 ints — only while that costs at most eight times an open-addressed table of (field, position) pairs, and is the table otherwise. FIX 5.0 SP2 numbers fields up to 50,002, so each generated SP2 group object allocated up to 200 KB, and a loaded SP2 `DataDictionary` — which primes every group's order since `4c75cd41` — held 3.8 GB; it holds 76 MB now. The ordering is unchanged (#86)
- **Ruby transports at exit** (#105): Ruby frees every object at exit in no particular order, and an initiator or acceptor freed after its store factory, log factory or application called into freed memory from its destructor, so any Ruby program that had created one crashed on the way out. An `at_exit` hook in `quickfix_ruby.rb` stops each one, waits for its thread, and deletes it while everything it uses is alive; the Ruby object gives up its pointer, so its finalizer does nothing. One whose callback is still running when the program ends, and will not return, the hook can only wait for and leave; Ruby then kills its other threads, which ends that callback, and frees everything, but runs every finalizer proc in between, while all is still alive. A proc there deletes what the hook left, in order (#224). The hook runs each `stop()` on a thread of its own and waits for it no longer than for the rest, since a threaded transport's `stop()` waits for its callbacks: run on the hook's thread, the `stop()` of a transport whose callback never returned held the program for ever (#240). Both close a transport holding its `close()` mutex, so a `close()` running on another thread when the program ends is left to finish, and the proc deletes the transport if Ruby ended that thread first. Without the mutex, the hook's `stop()` returned with that `close()`'s, and one of the two deleted the transport while the other's `stop()` had yet to read it, or found it gone and raised that it was still running (#276). So the hook also keeps the mutex of a transport it leaves with its `stop()` still running
- **Ruby: a transport whose `start` thread an exception ended** (#386): `#close` deletes a transport even when joining the thread that `start` made raises, and raises that exception afterwards. It did so only for FIX's own exceptions. Inside `module Quickfix` a bare `Exception` or `RuntimeError` is the FIX class of that name, and the binding's script meant Ruby's. Any other exception, such as one that the script raised into that thread, left `#close` before the delete at every call, and the exit hook as well: Ruby then freed the transport after its factories, and the process could crash. `start` raised `ObjectPreviouslyDeleted`, where it returns its thread, if a `#close` on another thread deleted the transport meanwhile
- **Ruby callback exceptions** (#112): an exception a Ruby `Application` callback let out reached upstream's `director:except`, which printed it and called `exit(1)` on the callback's thread; `exit` ran the process's static destructors, the binding's adapter tables among them, under the engine's running threads, which crashed or hung the process. A `Log` or `LogFactory` called Ruby with a bare `rb_funcall`, so its exception longjmped through the engine's C++ frames. Every Ruby director now prints the exception as Ruby prints an uncaught one, flushes Ruby's `$stdout` and `$stderr`, and leaves with `_exit(1)`; the FIX exceptions the engine expects are unchanged
- **Python callback exceptions** (#122): the Python binding's `director:except` printed the exception and called `Py_Exit(1)` on the callback's thread, which finalized the interpreter -- deleting the module's transports -- while the reactor thread was still inside them, and crashed the process. Every Python director now prints the exception as Python prints an uncaught one, flushes `sys.stdout`, `sys.stderr` and C's streams, and leaves with `_exit`: status 1, or a `SystemExit`'s own code
- **Python threads at exit** (#226): before Python 3.14, CPython ends a thread that takes the GIL once the interpreter has begun finalizing, with `pthread_exit`, whose unwind runs through every frame the thread is in. A program that ended with a daemon thread in `poll()` or `block()`, or with a callback running Python code, met that unwind in the binding's frames and aborted: `tryPythonException`'s `catch(...)` stopped it, which glibc ends the process for, or the GIL guard of a wrapper, or SWIG's holders of a callback's arguments, took the GIL again in a destructor during it, and `std::terminate` ended the process. A destructor now stops the unwind where it would enter those frames and hangs the thread there, as Python 3.14 hangs it itself, and the process exits around it. A callback only due when finalization begins is left to CPython: the unwind runs back through the engine, to a wrapper, which hangs the thread, or to the start of an engine thread, which ends, so a `stop()` that joins it during finalization still returns. One whose callback is running then hangs, and a `stop()` that joins it then waits for ever, as on 3.14, where before the process aborted
- **Python transports left running** (#241): a transport `start()` had started kept engine threads running on it until a `stop()` joined them, as did a threaded initiator a `poll()` had initialized, whose connection threads run between polls, but the binding held such a transport only through the program's references. When the last went, by a drop or at exit, `Acceptor.__del__` or SWIG's delete freed it under those threads: a heap-use-after-free under AddressSanitizer, and SIGSEGV, SIGABRT ("pure virtual method called") or "double free" without it. The binding now holds a running transport, as the Java binding does, from the `start()` or `poll()` that leaves it running until a `stop()` that leaves it stopped. A `stop()` from one of the transport's own callbacks cannot join the thread it runs on, so it leaves the transport held until a `stop()` made elsewhere. A dropped transport that is still running is no longer freed: it runs on, its sessions registered, until `stop()` or `close()`. An `atexit` hook stops every transport still running when the program ends, before finalization, while its threads can still call back into Python. The stop is the graceful one, which logs the peers out. The hook waits 30 seconds at most, and reports on standard error any transport still stopping then, one whose callback has not returned, leaving it to the process. Transports are not destroyed at exit
- **Ruby polled threaded initiators** (#256): a threaded initiator's first `poll()` connects each session on a thread of its own, which runs until `stop()`, but the binding held a transport only from the Ruby thread `start()` runs `block()` on, so a polled one was held only through the program's references. Once the last went, the GC freed it under those threads, and the next message or timer on the session crashed the process ("[BUG] Segmentation fault"). The binding now holds a threaded initiator from the `poll()` that leaves it running until a `stop()` that stops it, as Python does (#241), and the Java binding now does too. A dropped one runs on, its sessions registered, until `stop()`, `close()` or the `at_exit` hook, which stops it gracefully and deletes it, as before. A reactor transport's `poll()` runs only in the call, and a threaded acceptor's starts no thread: neither is held
- **Transports a `block()` left running, in Python and Ruby** (#263): a threaded acceptor's `block()` starts its listeners and returns, its engine threads running on until `stop()`, but neither binding held a transport after `block()`, so a dropped one was freed under those threads: a heap-use-after-free under AddressSanitizer. Both now hold it from that `block()` until a `stop()` that stops it, as after `start()` (#241) and a threaded initiator's `poll()` (#256); in Ruby, whose `start()` runs `block()` on a Ruby thread, a started threaded acceptor is held the same way. In Python, a `stop()` from a callback on one of a threaded transport's connection threads cannot join the thread it runs on, and a threaded initiator's `block()` returns while that callback runs on, or even before that `stop()` returns, while it joins another session's thread: such a `stop()` now holds the transport, from before the engine stops anything, until a `stop()` made elsewhere has joined the thread. A `stop()` from a callback a reactor transport's `block()` or `poll()` delivers on the caller's own thread ends that call and holds nothing. A dropped transport so held runs on, its sessions registered, until `stop()`, `close()` or the exit hook.
- **Ruby processes made with `fork`** (#336, #338): the binding runs the callbacks of threaded transports on Ruby threads that a thread of its own makes, the "quickfix spawner", which it starts with the first transport or log factory that needs one. A forked process inherited the record of that thread, but not the thread. So once a program had made a transport with an `Application` or `LogFactory` written in Ruby, a threaded transport run in a process it forked, its own or the program's, waited for ever at its first callback, and no process it forked ever ended, except by `exit!`, because the exit waited for that thread as well. A forked process now begins without a spawner, and starts one when it makes such a transport or runs one made before the fork
- **Locks in a process made with `fork`** (#342): such a process has a copy of every lock the library keeps for the whole process, as it was at that moment. One that another thread held stayed locked there for ever. So now and then a process that a busy Python or Ruby program forked hung when it made a transport, on the lock of the session registry, which every `sendToTarget` takes. A fork now waits for a change to the registry, or to the count of OpenSSL's users, to finish, and the new process gets new locks. It also begins without an admin server (`HttpAcceptPort`): it used to count its transports as users of the program's, whose thread it does not have
- **Transports in a forked process, in Python and Ruby** (#337): a process made with `fork` has a copy of the program's transports, which shares their connections and their listener. When it ended normally, the binding's exit hook stopped and deleted those copies as its own, and that shut the program's connections and its listening port down: one `fork { }` in Ruby, or one `os.fork()` in Python, could cut every session. The forked process itself took 10 to 15 s to end, or crashed, or never ended. Now the exit hook, `stop()`, `close()` and the collector leave the program's transports alone in a forked process. A transport becomes the new process's own once that runs it, with `poll()`, or with `start()` or `block()` if it was not running yet, so a program can still make its transports and then fork to become a daemon
- **Python out-parameters** (#124): a `std::string&` out-parameter built its string from `PyUnicode_AsUTF8` unchecked, so `None` or `bytes` aborted the process in eleven wrappers (`DataDictionary.getFieldName`, `Message.toString`, ...); it is a `TypeError` now, as is a non-int for an `int&`. The five `DataDictionary` lookups -- `getFieldName`, `getFieldTag`, `getValueName`, `getNameValue`, `getGroup` -- return `None` when nothing is found, where the dict of outputs made a miss look like a hit, and the out-parameter dicts no longer leak a reference per call
- **Exceptions freed in the Python and Ruby bindings** (GHSA-px5q-796g-rqjh, `0f299263`; GHSA-qqx2-5vrv-ww8r, `22dcd7ba`, `9911c512`): an exception that passed between the application and the engine, such as the `RejectLogon` of a refused Logon, was never freed, so a peer could make the process grow without limit
- **`OdbcStore` reads a message of any length** (GHSA-rv8v-mqrc-p76q, `63ccd2f3`, `f619864f`): a stored message over 4,095 bytes was read back past the end of a buffer on the stack. A database that could not be reached ended the process at the session's next message; it now costs the session its connection
- **A number counts to the end of its text** (GHSA-3h4j-7gf8-gw4w, GHSA-6q76-xjpp-6m8g, `f8e81d41`): `DoubleConvertor` checked a received number only up to its first null character and then read it as NaN. Every comparison with NaN is false, so a limit check in an application could let such a price or quantity through. It also wrote the zeros of a padding into 32 bytes on the stack without a look at their size, which 16 places could overrun. The year of a time with more than four digits went in front of its buffer in the same way. A number with a null character is now malformed, a padding can have any length, and a time that does not fit its places throws `FieldConvertError`. Both are in `FieldConvertors.h`, so programs have to be built again
- **Numbers are written without an exponent** (#393): from 10^15 on `DoubleConvertor` wrote a number as `1e15`, or `1.23456789012346e15`. FIX has no such notation, and this library refused to read it back too. It now writes every digit in front of the point: the fewest that read back as the same number, then zeros. NaN and infinity, which went out as `NAN` and `INF`, throw `FieldConvertError`, and a number of 0.0001 or less is padded to as many places as asked for, no longer to 15 at most
- **Per-session ReconnectInterval** (#125): each initiator kept one reconnect interval and one last-attempt time, and every session's `doConnect` overwrote the interval with its own, so the session that connected last set the retry pace for all of them. `Initiator::connect` now starts a disconnected session only when its own `ReconnectInterval` has passed since its last attempt, timed on the steady clock; the transports call it on every tick. A `ReconnectInterval` that is not a number is a `ConfigError` at construction. No layout change: the timing lives in `Initiator`'s unused `m_sessionState` slot, and the transports' old members were left unused; `m_lastConnect` has since timed the reactor initiators' once-a-second sweep (#157) and reconnect pass (#283), and a threaded initiator's reconnect from `poll()` (#280)
- **An initiator checks its hosts when it starts** (#365): `getHost()` read a session's host and port settings only for an attempt to connect, and three of the four initiators dropped the `ConfigError` for one that it could not use. With a port out of range, or a `HostSelectionPolicyPriorityStartOverInterval` that is no number, the session never connected and never said so, perhaps from the day its first host failed. `HostDetailsProvider::check()` now refuses such a setting in `onConfigure()`, as the socket options are, and with it a session without a first host, an unknown `HostSelectionPolicy` and a numbered host that is never reached. What an attempt throws all the same is written to the initiator's log.
- **PRIORITY fails over from a host that does not answer** (#369): with `HostSelectionPolicy=PRIORITY`, `HostDetailsProvider::getHost()` returned to the first host whenever `HostSelectionPolicyPriorityStartOverInterval` had passed since the last attempt to connect, however that attempt had ended. A session whose attempts took at least that long to fail therefore never tried its second host: with a silent first host an attempt lasts about 135 s on Linux, and the default interval is 120; a `ReconnectInterval` or `LogonTimeout` that is not shorter than the interval did the same. An attempt that led to no logon is now always followed by one at the next host. The interval decides only after a logon, or after a time without attempts, when the session was disabled or outside its hours or its initiator was stopped. `Initiator::connect()` keeps the mark beside the attempt's time, in a private map, so no layout changes, and `getHost()` got a third argument for it in an overload.
- **An attempt to connect has a time limit** (#370): the TLS handshake and the answer to a Logon had one, but an attempt to connect to a host that did not answer at all lasted until the kernel gave up, about 135 s on Linux, and only then was the next host tried. Every initiator now gives an attempt up after the session's `LogonTimeout` (10 s by default), and logs "Timed out waiting for the connection" before "Connection failed". The reactors drop such a pending socket from `onTimeout()`. The threaded transports use a `socket_connect()` with a limit. A session whose connections take longer than that needs a larger `LogonTimeout`.
- **Python director mutex** (#109): SWIG 4.3.0 generates a `Swig::Mutex` whose `unlock()` frees the lock and whose destructor only releases it. The mutex guards a director's ownership map, which a `LogFactory` written in Python takes on every `create`, so the second `Log` it returned locked and freed freed memory and the program aborted while its transport created sessions. `src/python/swig.sh` swaps the two calls back in the generated wrapper, and fails if SWIG's text changes
- **Transports collected with their factories** (#201): a transport's destructor destroys its sessions' stores and logs, and its own log, through the store and log factories it was made with. The Python, Ruby and Java bindings kept those alive only from the transport's own object, so a collector that found the transport and them garbage together -- Ruby's GC, Java's finalizer thread, Python's cycle collector -- freed them in its own order, and a factory freed first crashed the destructor. Each binding now holds them from a root, from the transport's construction until its C++ object has been deleted. So a factory that refers to its transport, directly or through its application, keeps it, and its sessions registered, until that reference is cleared or, in Java, Ruby or Python, the transport is closed (#207). Collected together, those crashed before, except in Python through the application, which was collected cleanly and is now kept. Holding the application the same way would keep one that refers to its transport, and the transport, for ever, so instead the Ruby binding holds it only while an acceptor session is logged on (#204)
- **Ruby's M:N thread scheduler** (#277): Ruby 3.3's M:N scheduler, which `RUBY_MN_THREADS=1` turns on, runs Ruby threads on a shared pool of native threads, while the Ruby binding keeps each Ruby thread's state in C++ `thread_local`s, which belong to the native thread: the callback a thread runs, the frames of its calls made without the GVL, the count `close()` refuses by. A Ruby thread switched out inside a callback left that state to the next Ruby thread on its native thread. With a threaded transport and a second Ruby thread calling the binding, the process crashed within a second of logon, or hung in `stop()`: that thread's call was handed to a frame on the engine thread's stack that had returned, a stack-use-after-return under AddressSanitizer. With a reactor transport, `close()` from a callback that had moved was no longer refused. The binding now refuses to load when the VM has M:N on, as it reports in `RUBY_DESCRIPTION` (`+MN`), with a `LoadError` that names `RUBY_MN_THREADS`, before it defines any class.

### SSL/OpenSSL
- **X509 leak**: Added `X509_free()` after `SSL_get_peer_certificate()`, now in `checkSSLClient()`, which `ee3b1780` split out of `acceptSSLConnection()`
- **EVP_PKEY leak**: Added `EVP_PKEY_free()` after `X509_get_pubkey()` in `typeofSSLAlgo()`
- **findCAList leaks**: fixed the leaks it had on every call (`7bc5c74e`)
- **Why a certificate was refused is in the log** (#354): the library printed it to the program's stdout, and an initiator's log had only "SSL_connect failed with SSL error 1". All four SSL transports now log whose certificate the peer has, or why it was refused, and each logs why a handshake failed, also when the counterparty reset the connection, of which two of them said nothing, and one had no line at all for a client that did so at once. Such a client is named by its address instead of UNKNOWN, by the acceptors without TLS too. The reactors read a connection that `poll()` reports in error alone before they drop it, since the read is what says why: a reset that arrives just as `poll()` is called can be reported so. The library prints nothing about TLS any more
- **SSL descriptors closed once**: each SSL connection's descriptor has exactly one owner and is closed once (#25, `d0819d09`)
- **Server verified by default**: an SSL initiator verifies the server's certificate — against the configured CA, or the system's default trust store when none is configured — and checks that it names the host or address connected to; `CertificateVerifyLevel=0` is the only opt-out. A configured CA is the only trust anchor, and an acceptor honours `CertificateVerifyLevel` with or without one. Upstream verifies nothing unless a CA is configured and never checks the name (GHSA-rh2f-46w4-p7j3, `36c2baaf`)
- **Revocation lists on both sides** (GHSA-g559-mvc8-295g, `3bbce57b`): only the acceptors loaded `CertificateRevocationListFile` and `CertificateRevocationListDirectory`. An SSL initiator ignored them without a word, and logged on with a server whose certificate its CA had revoked. It now loads them as an acceptor does, so with either setting it needs a list that has not expired from every CA of the server's chain
- **Settings out of range are refused** (#367): an acceptor with a `CertificateVerifyLevel` other than 0, 1 or 2 asked no client for a certificate, as with 0, and nothing said so. The control panel listened on `HttpAcceptPort` modulo 65536, and for 0 on a port that nothing named; a `TimestampPrecision` outside 0 to 9 was ignored. Each is now an error at start that names the setting and its range
- **Threaded TLS**: `ThreadedSSLSocketConnection` waits with `poll()` rather than `select()` (GHSA-ppch-w7ph-7qw4, `1c707427`), and its handshake runs on a non-blocking socket so the ten-second deadline fires (`b51bde5f`)

### Transport
- **TLS handshake stepped from the reactor**: `SSLSocketAcceptor` steps `SSL_accept` from the reactor's read and write events, with a 10 s deadline, instead of completing each handshake inline (GHSA-ph6x-vg87-665p, `ee3b1780`)
- **First message read incrementally**: both reactor acceptors read a connection's first message one readiness event at a time, with a 10 s setup deadline (GHSA-4jw9-9f3x-55wx, `98e23483`)
- **One owner per reactor descriptor**: teardown closes the listening socket once instead of up to three times, and closes connections still waiting in the monitor's connect set, which it used to leak (#29, `bd123e3a`)
- **Dropped sockets stay open until reported**: `SocketMonitor::drop()` keeps a descriptor open until its drop has been reported, so a reused number cannot receive another socket's report (#26, `f5d9c9ab`)
- **Threaded teardown from the owning thread**: other threads shut a threaded connection's socket down, and the connection's own thread closes it, once (#27, #28, `c3ce6f24`)
- **Setup deadline on every acceptor**: an accepted connection that has not logged on within ten seconds is dropped, and one whose Logon its session cannot use is dropped at once (#71); the threaded acceptors keep listening after a failed `accept()` (GHSA-x32r-xvq9-g2g9, `063a9e5b`, `b51bde5f`)
- **Pending-connection limit**: `MaxPendingConnections` bounds how many accepted connections that have not logged on each acceptor holds; a new one beyond it is closed at once. Off by default (#72, `8106631a`)
- **Allow-list before the first message**: `AllowedRemoteAddresses` is checked on every acceptor before the first message reaches the session (GHSA-2ppv-6433-rfh2, `6347ee9d`)
- **A refused connection never reaches its session** (GHSA-vf94-f5cj-459h, `38b63860`, `80c35a97`): each acceptor gave the connection its session first and checked the port's sessions and `AllowedRemoteAddresses` second, so a connection it then refused had already changed the session, and on the threaded acceptors could be served. All four now check first
- **A first message that cannot be read** (GHSA-95gg-x7vh-5xwv, `23a09468`): an acceptor finds the session of a connection's first message by its header. `Message::setStringHeader()` threw for a field whose tag is no number, and nothing handled that on a threaded acceptor's connection thread, so anyone who could connect ended the process. The header now ends at such a field. The message is refused with a line in the log of the session it names, or in the transport's, and only its connection is closed
- **Session timers under load** (GHSA-j7qq-wr8v-wjcx, `3f6a668f`, `9d37f756`): `SocketAcceptor` and `SSLSocketAcceptor`, and the reactor initiators when driven by `poll()`, ran the sessions' timers only when there had been nothing to read for a second, so one connection that kept sending stopped the heartbeats and timeouts of every quiet session. They now run once a second
- **An attempt that fails early is made again** (GHSA-v8wm-q77x-629v, `f3ab88a5`): `SocketInitiator` and `SSLSocketInitiator` marked a session as connecting before its attempt had a socket, so one that failed for want of a file descriptor was never made again, and `SocketInitiator` took a connect that had failed at once for a connection. `SocketConnector::connect()` returns `INVALID_SOCKET_HANDLE` for an attempt that cannot start
- **HTTP admin server restricted**: it listens on 127.0.0.1 unless `HttpAcceptAddress` says otherwise, changes state only on a POST, refuses a Host that is a DNS name other than `localhost` and a POST from another Origin, and closes each request's socket once; it still has no authentication (GHSA-7hm8-h6g7-8vf3, `da37aab8`)
- **The admin server's pages arrive whole** (#345): it handed each page to a non-blocking socket once and ignored how much was taken, so what did not fit the socket's buffer was lost, and nothing in the reply said so: with a LAN's packet size, a client that began to read a third of a second late got 274 of 1,500 sessions, in a page that looked whole. It now sends the rest as the client takes it, for up to ten seconds in all, since one thread serves its clients in turn, and states the page's `Content-Length`
- **Admin server links for any session name** (#329): the pages put CompIDs and qualifiers into their links as they are, and compared what came back undecoded, so a session whose name holds a space, `&`, `#`, a quote or `<` could not be viewed, reset, refreshed or changed there, and next to a session `A` the links of `A&B` opened `A`'s page, with its reset button. Every parameter is now percent-encoded in a link and decoded when it is read, and all text on the pages is escaped
- **A time limit for each request to the admin server** (GHSA-4cxm-mq38-rrj3, `d2ab722f`): one thread serves its clients one after another, and only the time between two reads was limited, so a client that sent its request a byte at a time kept the others waiting, and with them the `stop()` of the last transport that uses the server, for up to 68 minutes. A request now has five seconds
- **One stop at a time**: `Acceptor::stop` and `Initiator::stop` with more than one caller -- a signal handler's and an application's teardown, say -- let the second return while the first still joined the transport's threads, so destroying the transport then destroyed it under them, and two arriving together both ran the whole stop and joined the same threads. A second caller now waits for the first to finish, except on one of the transport's own threads, which that stop joins and which returns at once as before (#174). A `stop()` made from a callback on one of those threads -- a reactor transport's, or a threaded transport's connection thread -- cannot join the thread it runs on, and used to forget it, so a later `stop()` from elsewhere returned at once and the transport could be destroyed under the callback. It now leaves that thread for the later `stop()` to join; with none, the thread lets itself go as it ends (#255). A `stop()` made from a session's `Log` event while an initiator connects runs on the thread inside `connect()`, which holds the initiator's lock -- and on a threaded initiator's `start()` or `block()` path held the transport's too. It joined connection threads waiting for those locks, and never returned; with none yet to join, it returned, and `connect()` went on starting sessions whose threads nothing joined. It is now made once that `connect()` is done, which starts no further session; it returns before the initiator is stopped (#264)
- **Graceful stop on the `poll()` path** (#203): a `poll()`-driven `SocketAcceptor` or `SSLSocketAcceptor` stopped with `stop()` logged nobody out -- no reactor thread drove the queued Logout during the wait, and `stop()` re-enabled the sessions, discarding it -- while `onPoll()`'s stopped-drain deadline, a local reset every call, never elapsed, so `poll()` returned true for ever while a peer stayed connected. `stop()` now hands the drain to `onPoll()`: with the sessions left disabled it sends the Logout, reads the peer's answer or waits five seconds, then disconnects what remains and closes the server as the blocking path's tail already did, and re-enables the sessions. The Logout goes out, `poll()` returns false, and a silent peer's `onLogout` arrives from `poll()` rather than the destructor (which in the bindings is the crash of #204). This graceful close needs the application to keep polling until `poll()` returns false. A `poll()`-driven transport stopped and then destroyed without polling again sends no Logout and disconnects its sessions from the destructor, as before; and its listener, which a plain `SocketAcceptor` used to close inside `stop()`, now stays bound from `stop()` until the drain ends or the transport is destroyed (as `SSLSocketAcceptor`'s already did, its `onStop()` being empty). The blocking `start()`/`block()` paths tear down at once, unchanged. A transport stopped on the `poll()` path and restarted with `start()` or `block()` before polling to false still had its listener bound and its sessions disabled, so the restart failed to bind -- having overwritten the old server, which leaked and stayed bound past destruction -- and logged no one on; one polled to false and then `block()`ed was still taken for `poll()`-driven, so its next `stop()` returned at once and left its sessions disabled (#222). `start()` and `block()` now finish such a stop first, as polling to false would, delivering its callbacks on the calling thread: up to five seconds while a peer stays logged on. A `stop()` made on another thread once `start()` or `block()` is under way, and before it has marked the transport started -- the whole of that drain included -- cancels the start: `start()` or `block()` returns once the drain is done, with the transport stopped. It used to find the transport still stopped and do nothing, and the transport then started -- so a binding's `close()`, which stops the transport and then waits for the call in progress, freed the transport that call went on to start, or waited for ever for the `block()` running it. A `stop()` from a callback the drain delivers belongs to the stop being finished and does nothing, as it does while polling to false; the restart goes ahead. `poll()` now holds the transport for its whole call, so a `start()`, `block()` or `poll()` from a callback it delivers, or from another thread meanwhile, throws, as one during a `start()` thread or a `block()` already did; `start()` or `block()` on a transport `poll()` has started and nothing has stopped throws rather than bind a second listener; and a `poll()` after a `start()` or `block()` run has stopped initializes the transport again. `SocketInitiator` and `SSLSocketInitiator` fared worse (#221): their `stop()` waited ten seconds for a logout no thread drove, then marked the sessions disconnected and re-enabled them, discarding the Logout, and `poll()` returned false at once -- the session stayed logged on with its connection open, the peer was never logged out, and the application got no `onLogout`. They now drain the same way: `stop()` returns at once, the Logout goes out on the polls after it, and `poll()` returns false once no session is logged on or five seconds have passed, with every connection closed -- a silent peer's `onLogout` arriving there -- and the sessions enabled again. `stop()` disables every session for the drain, one still connecting included, so a connection completing meanwhile sends no Logon. `start()` and `block()` finish such a stop first, and a `stop()` meanwhile cancels them, as for an acceptor. Unlike an acceptor's, an initiator's `start()` or `block()` may still take over a transport `poll()` has started and nothing has stopped -- it binds nothing -- and runs it on. On every reactor transport, once `poll()` has returned false on a stop it was driving, it goes on returning false and initializes nothing until a `start()` or `block()`, so a loop that keeps polling after false never undoes its own `stop()` (upstream's `poll()` initialized only on its first call); `Acceptor.h` and `Initiator.h` now say so (#235). A forced `stop(true)` on the `poll()` path took `stop()`'s ordinary teardown instead, which logs the sessions on again at once and so discarded the Logout with no thread to send it: an acceptor's peers stayed connected, their sessions active, until the drain's five-second cutoff dropped them, and an initiator's session stayed logged on, its connection open and unread, while `poll()` returned false at once. `force` skips only `stop()`'s own wait for the sessions to log out, which a reactor transport's `poll()` path does not make, so a forced stop there now hands over the same drain as `stop()` (#232): the Logout goes out on the polls after it, and a plain `SocketAcceptor`'s listener, which a forced stop closed at once, stays bound until the drain ends, as after `stop()`. Off the `poll()` path a forced stop is unchanged: on `block()`, and on an initiator's `start()`, it still sends no Logout or never reads the answer (#281)
- **Threaded initiators reconnect when polled** (#280): driven by `poll()`, `ThreadedSocketInitiator` and `ThreadedSSLSocketInitiator` attempted each session once. The first `poll()` connected the sessions and every later one did nothing, each returning false, so a session whose attempt failed -- its counterparty not up yet -- or whose connection dropped stayed down, its `ReconnectInterval` ignored, and nothing said so. `start()` and `block()` reconnect from their own loop, and a reactor initiator's `poll()` from its sweep. A threaded initiator's `poll()` now makes that loop's pass, once a wall-clock second until the initiator is stopped, so a session that is down is started again once its own `ReconnectInterval` has passed. It still returns false, there being nothing else for it to run: an application that polls on after false now gets back each session that goes down, and one that polls only while `poll()` returns true polls once, as before. After a `stop()`, a `poll()` starts nothing (#235), and during a graceful one nothing starts a session that was down (#282)
- **A graceful initiator `stop()` starts no session** (#282): `Initiator::stop()` disabled only the sessions connected as it began, and the transport's reconnect passes went on until the end of its wait for them to log out, up to ten seconds: on `start()`'s thread, on `block()`'s caller, and in a threaded initiator's `poll()` on another thread (#280). A session down as the stop began was started as soon as its counterparty came up, and logged on, as did one whose connection was still being made: not among the sessions being logged out, it got no Logout, and the wait ran its full ten seconds. Then a threaded initiator dropped it without a Logout, and a reactor initiator's `start()` or `block()` left it logged on, nothing reading it, until the initiator was destroyed; `stop()` took 14 to 15.5 s instead of about 3. `stop()` now disables every session as it begins, as the `poll()` path's drain (#221) and `Acceptor::stop()` already did, and enables them all again as it ends: nothing starts a session during the stop, and a connection already being made sends no Logon. On a reactor initiator's `start()` or `block()` path that connection is still left open after the stop, and a restart logs its session on over it (#250)
- **A polled reactor initiator reconnects once a second** (#283): driven by `poll()`, `SocketInitiator` and `SSLSocketInitiator` made a reconnect pass at every poll that found nothing ready. `poll()` polls with a zero timeout, so each such poll counted as a timeout, and the timeout's sweep made the pass. With a `ReconnectInterval` of 1 or more each session still waited its interval, but 0 spaces nothing, so a down session was attempted again as soon as its refused attempt was reported: 528 to 701 attempts in 2.5 s at a 1 ms poll, against 3 on `start()` and 4 on a polled threaded initiator. The sweep now makes its reconnect pass at most once a wall-clock second on every path, as `start()`'s loop has since #157, and still runs the session timers at every timeout. A `ReconnectInterval` of 0 now retries a down session once a second however an initiator is driven, and a polled reactor initiator notices a session due a retry at the next wall-clock second, as `start()` does, rather than at the next idle poll
- **A threaded acceptor's failed start releases its ports** (#247): `ThreadedSocketAcceptor` and `ThreadedSSLSocketAcceptor` bind their ports one at a time, and when one failed to bind, those bound before it stayed bound, with no thread to accept on them, until a `stop()`: a connection to one was accepted and never read, a retried `start()` or `block()` failed on the first of them with an error naming a port no other process held, and an acceptor destroyed without a `stop()` kept them bound until the process exited. The failure now closes the listeners that start had bound, as the reactor acceptors close a partly bound server, and only those: a running acceptor's listeners, which another `start()` reached until #252 refused it, stay open.
- **A signal no longer fails a threaded initiator's connection attempt** (#249): `ThreadedSocketInitiator` and `ThreadedSSLSocketInitiator` make each attempt on the session's own thread, with a blocking `connect()` and, over TLS, a blocking `SSL_connect()`. A signal handled on that thread by a handler installed without `SA_RESTART`, as Ruby's `trap` and Python's `signal.signal` install theirs, interrupted either call, and the initiator took the interruption for a failed attempt: it logged "Connection failed" or "SSL_connect failed with SSL error 2", closed the socket, and the session waited a whole `ReconnectInterval`, 30 s by default, before trying again. `socket_connect()` now waits for an interrupted connection as for a non-blocking `connect()` and returns its outcome, where it returned -1 with `EINTR`; it is exported, and a consumer's own blocking call changes the same way. The TLS initiator calls `SSL_connect()` again, as the established connections' reads take an interrupted wait (#238). A `stop()` still ends an interrupted attempt promptly, and since #288 one that lands before the thread's `connect()` too.
- **A threaded TLS initiator's handshake has a deadline** (#248): `ThreadedSSLSocketInitiator` ran `SSL_connect()` on a blocking socket with no deadline, so a server that accepted the connection and never answered the handshake, as a proxy in front of a server that is down can, held the session's connection thread for as long as the initiator ran, and the session never reconnected. The handshake is now stepped on the socket made non-blocking for it, waiting in `poll()`, and given up after ten seconds, as long as the reactor initiator and the TLS acceptors give theirs: it logs "SSL Handshake took too long to complete", and the session tries again after its `ReconnectInterval`. A `stop()` still ends a handshake waiting for the server at once; one waiting to write to a server that does not read ends at the deadline
- **A threaded initiator's `stop()` ends an attempt it lands before** (#288): `ThreadedSocketInitiator` and `ThreadedSSLSocketInitiator` end each connection thread's attempt by shutting its socket down, and a thread yet to call `connect()` -- waiting for the transport's lock, or resolving a `SocketConnectHost` that is a host name -- took that shutdown before its `connect()`. Linux fails such a shutdown, and the blocking `connect()` that followed went ahead: to a server that drops SYNs, as a firewalled or overloaded one does, `stop()` waited until the kernel gave up on the attempt, about two minutes by Linux's defaults. `socket_connect()` now connects a blocking socket without blocking, waits in `poll()` for the outcome, and gives the socket back its blocking mode. A socket shut down before its attempt ends the wait at once: the attempt fails, `ENOTCONN`, unless the server has already answered, as one on the same host can, and then the connection is made after the stop, as before, and ends at once on its shut-down socket. One shut down during its attempt is reset, `ECONNRESET`, as before. Either way the `stop()` takes about as long as one that lands during an attempt. A non-blocking socket's `connect()` is unchanged. `socket_connect()` is exported, and a consumer's own blocking call gets the same outcomes by another route: a send timeout (`SO_SNDTIMEO`) bounds the wait as it bounds a blocking `connect()`, which then fails with `EINPROGRESS`. A lookup under way still runs to its end, so a `stop()` that lands in one waits for the resolver
- **An initiator's source is bound, or the attempt fails** (#245): `SocketConnectSourceHost` and `SocketConnectSourcePort` say where an initiator connects from. `SocketInitiator`, `SSLSocketInitiator` and `ThreadedSocketInitiator` went on with an attempt whose bind had failed -- the port held by another socket, or by this side's previous connection from it in TIME_WAIT -- and connected from a port the system chose; `socket_bind()` passed a host name through `inet_addr()`, which made it 255.255.255.255, so Linux bound the port and ignored the name; and `ThreadedSSLSocketInitiator` never bound a source at all. The event log named the configured source either way. Each initiator now binds the source on the thread that connects, resolving a host name there as it resolves the destination, and a source that cannot be resolved or bound fails the attempt: the session's log says why ("Could not resolve source host", or "Could not bind to source" with errno's text, before "Connection failed"), the socket is closed, and the session tries again after its `ReconnectInterval`. When `connect()` then reports why a connection from the source failed -- on the threaded transports always, on the reactor's when it fails at once, as it does when a connection between the same addresses and ports exists -- the log says that too ("Could not connect from source"). A fixed port is bound with `SO_REUSEADDR`, so that a reconnect can take it while the previous connection from it is in TIME_WAIT. To the same destination, Linux allows that only if the previous connection used TCP timestamps, which both ends must support (on Linux, `net.ipv4.tcp_timestamps`, on by default); without them, each attempt fails, logged, until the TIME_WAIT ends, a minute after this side closed the connection. `SO_REUSEADDR` also lets two sessions configured with the same source bind it: to different destinations both connect, and to the same one the second fails, logged. `ThreadedSSLSocketInitiator`'s "Connecting to" event names the source, as the other three do. `socket_bind()` resolves a host name, and fails with `EADDRNOTAVAIL` for one that resolves nowhere; `Utility.h` adds `socket_bindSource()` and `socket_sourceConnectError()`, and `SocketConnector` a `connect()` overload that reports why the source failed an attempt. No layout changed: `ThreadedSSLSocketInitiator` hands its connection thread the source in a structure of its own, not a member of the exported `ThreadedSSLSocketConnection`
- **A refused connection is not reported connected** (#246): on the reactor transports, a connection attempt that fails, refused or timed out, leaves its socket writable as well as in error, and the reactor handled the writable first: it reported the socket connected, and only then in error. `SocketInitiator` logged on into it: the application's `toAdmin` was shown a Logon, the Logon was stored and its `MsgSeqNum` used up, and `onLogout` followed for a session that had never logged on. While the counterparty was down, that used up one sequence number every `ReconnectInterval`, 2,880 a day at 30 s, and the next real Logon carried a `MsgSeqNum` that many above what the counterparty expected. `SSLSocketInitiator` logged a connected socket and a failed handshake. A socket still connecting that is in error is now reported in error alone, and both initiators log "Connection failed" for it, as they do when `connect()` fails at once and as the threaded transports do for every failed attempt. The reactor acceptors, whose accepted sockets wait in the same set until their first write event, get the same calls as before
- **A disconnected session makes no Logon** (#290): on `SocketInitiator` and `SSLSocketInitiator`, a session disconnected while its connection was still registered -- by its counterparty's Logout, read on that connection, or by another thread -- was still driven through the connection until the reactor reported its drop: by the sweep that follows a `block()` once a wall-clock second, and, on `SocketInitiator`, for a connection another thread shut down while it was being made, by the report that it had connected. `Session::next()` then made a Logon it had no connection to send on: `toAdmin` was shown it, the Logon was stored and its `MsgSeqNum` used up, so the next real Logon carried a `MsgSeqNum` one above what the counterparty expected, and the drop's `disconnect()` reported `onLogout` a second time for one logout. `Session::next()` now makes a Logon only when the session has a responder to send it on, checked under the lock `disconnect()` takes to clear it, which covers every transport and every caller
- **A disconnected connection hands its session nothing more** (#300): each transport's read loop handed every message in its read buffer to the session, with no check that the connection still served it. When a logged-on counterparty's Logout and a Logon were read together, the Logout was answered and the session disconnected, and then the Logon logged the session on again with no connection: `onLogon`, and a Logon answer numbered and stored but never sent. The reactor transports' teardown logged it out again, so the application saw `onLogon` and `onLogout` twice for one logon, the sequence numbers were left one ahead, and the counterparty's next Logon was refused as too low. On the threaded transports nothing logged it out: it stayed logged on with no connection until the counterparty's next Logon, which was refused and logged it out, or until `stop()`. Each read loop now stops once its connection is disconnected, and a threaded connection that ends after a disconnect logs out a session still logged on, as the reactor transports' teardown does. A reactor initiator that gives its connection up for a garbled message before the logon hands on nothing behind it either (#351). A disconnect made from another thread, or from the session's own callbacks, while a Logon is being handled still lets that Logon complete (#303); the session is now logged out when its connection ends.
- **A connection's first read is handled whole** (#304): the reactor acceptors handed a new connection's first message to its session and left whatever the counterparty had sent right behind its Logon -- an order, a TestRequest, a ResendRequest -- until the counterparty next sent something, which could be a heartbeat interval later. They now go on with the rest of the read, as the threaded acceptors always did
- **A logout times out whatever the heartbeat interval** (#352): a counterparty that did not answer a Logout stayed logged on for as long as it liked if it had logged on with `HeartBtInt=0`, or with an interval shorter than `LogoutTimeout` and kept its heartbeats up. `Session::next()` returned for an interval of 0 before it looked at the limit, and otherwise went on sending heartbeats, each of which started the limit again. A session sends no heartbeats of its own after its Logout now, as the standard asks. Only filling a gap gives its counterparty more time. A heartbeat was also numbered, and never sent, after a logout had timed out, so with `ResetOnDisconnect=Y` the next session could begin at 2.
- **A disconnect during a Logout ends only its own connection** (#376): `Session::generateLogout()` noted the Logout after sending it. If the application disconnected the session meanwhile, from `toAdmin()` or from another thread, the note stayed, and on the threaded transports the next connection was ended after `LogoutTimeout`
- **A refused first message is logged on every acceptor** (#307, #325): a connection whose first message names a session but is not a Logon is closed. The threaded acceptors' session logs that message and "Logon state is not valid for message"; `SocketAcceptor` and `SSLSocketAcceptor` closed the connection and logged nothing. They now log the same two lines in the session's log. When the message named a session of another port or transport, it was the threaded acceptors that logged nothing. They now log it in the acceptor's log, after "Session not found for incoming message", as the other two do
- **A reactor initiator's stop closes what it leaves** (#250): on the `start()` and `block()` paths, `SocketInitiator`'s and `SSLSocketInitiator`'s `stop()` left open, until the initiator was deleted, every connection whose session was not logged on: one whose Logon the counterparty had not answered, one still being made as the stop began, on `SSLSocketInitiator` one still in its TLS handshake, and that of the session whose `Log` event made a `stop()` in the run's first `connect()` pass (#264). A session whose Logon went unanswered kept it sent, so after a restart its new connection carried no Logon until `LogonTimeout` dropped it and a third connection logged on, and a restart logged a session on over a connection that was still being made when the stop began. The end of `onStart()` now drops what is left, as the `poll()` path's drain does (#221): each session is disconnected, which resets its logon state, and a restart connects afresh. Each run's thread claims the connector's monitor as it begins (`SocketMonitor::claim()`), so that the drain closes every connection even when a stop ends the run before its first pass. A session still logged on there after a forced `stop(true)` is disconnected too, with its `onLogout`, where it was left logged on and enabled; its Logout exchange is #281's
- **An initiator made before a fork sleeps in the new process** (#339): `SocketInitiator` and `SSLSocketInitiator` have, from their constructor on, a socket pair that wakes their `poll()`, and a process made with `fork()` shares it. Deleting the initiator shut the pair down, in both processes, so when a program made its initiator, forked to become a daemon and let the first process end normally, the daemon's `poll()` returned at once from then on: its sessions worked, but its thread used a whole core. The pair is now closed without the `shutdown()`. The connections are still shut down, so in C++ a process forked while they are up must leave by `_exit()`, or it ends them for both; in Python and Ruby it leaves them alone (#337)
- **A running threaded acceptor refuses another start** (#252): `ThreadedSocketAcceptor` and `ThreadedSSLSocketAcceptor` run on once the call that started them has returned, so nothing marked them as processing: a second `start()`, `block()` or first `poll()` initialized them again and failed to bind their own port, an error that a caller retrying a failed bind retried for ever. `start()`, `block()` and a first `poll()` now refuse an acceptor that `start()` or `block()` started and nothing has stopped since, with an error that says so, as `start()` and `block()` already refused one `poll()` had started (#222). A start whose initialization fails leaves the acceptor stopped, so it can still be retried, and a `stop()` after it has nothing to tear down: it no longer counts out an admin server the failed start never counted in (#287). And two calls made at once on any acceptor can no longer both get past the check that refuses a call while another is processing (the initiators' half is #294).
- **A `stop()` during a first `poll()`'s initialization waits for it** (#253): `start()` and `block()` mark the transport as initializing, so that a `stop()` made meanwhile waits for the initialization, or, made from one of its own callbacks, cancels it and is made once it ends (#233). A first `poll()` made no such mark. A `stop()` made while it initialized the transport -- from another thread, or from the `Log` events an SSL transport's initialization makes -- tore the transport down beside `onInitialize()` and returned with the initialization still going, so an application that then destroyed the transport destroyed it under `poll()`. A `stop()` from another thread could also begin before that `poll()` made a reactor transport `poll()`-driven and decide after it, handing its teardown to the drain unannounced: a `start()` that met it returned at once and left the drain to a `poll()` that might never come, with the sessions disabled (#251). A first `poll()` is now marked the same way. It also makes a reactor initiator `poll()`-driven before its first connection pass rather than after it: a `stop()` made from that pass's `Log` events (#264) took the full teardown, whose `onStop()` does nothing on `SocketInitiator` and `SSLSocketInitiator` -- their `onStart()` closes what is left as it ends (#250), and no `onStart()` runs under `poll()` -- so the connection the pass made stayed open. The polls after it now close it, as they do for every later pass.
- **A transport's `stop()` counts the admin server out only if its `start()` counted it in** (#287, #254): one admin server serves a process, counted in by each `start()` of a transport with an `HttpAcceptPort` and out by its `stop()`, and stopped at zero. Every `stop()` that found its transport running counted out, so a transport run by `block()` or `poll()`, which never count in, or one whose `start()` failed before counting in -- an initiator's failed initialization, or the admin port taken -- counted out another transport's `start()`, and as the last count stopped the admin server under the transport that had started it. Among those `stop()`s is the one a `start()` waits for since #251, of a reactor transport `poll()` drives: as the last count it joined the admin server's thread, which runs a confirmed session reset's `toAdmin()` and `onLogout()`, so the `start()` waited through application code, for ever if its caller held a lock that code takes. Each transport now records whether its `start()` counted it in, in padding, so no layout changes. `block()` and `poll()` still run no admin server, as upstream's never did; `configuration.html` now says so.
- **Application reached by a transport's destructor after it is freed** (#204): `~SocketAcceptor` and its SSL and threaded twins log out every session still logged on, through the application the transport was made with. The bindings kept the application alive only from the transport's own object, so a `poll()`-driven acceptor dropped with a session logged on reached that `onLogout` on an application its collector had already freed (#203 narrowed it to a transport destroyed without a drained `stop()`). **Ruby** roots the application from C++ while an acceptor session it serves is logged on and releases it once the last has logged out, so the destructor reaches a live application; the cost is the one #201 took for a factory -- an application that refers to its transport keeps it, and its session registered, while logged on, a leak in place of the crash, released by `close()` (#207) or by polling to false after `stop()` (#203). An initiator is never pinned, its destructor calling no `onLogout`. A `SynchronizedApplication` or a `NullApplication` is no director: Ruby hands the engine that C++ object itself, so the transport holds it and the pin cannot, and dropped with a logged-on acceptor it crashed the destructor the same way. Its delete instead waits until every transport made with it, and every `SynchronizedApplication` wrapped around it, has been deleted, which roots nothing (#223). **Python** instead gives `Acceptor` a finalizer (`__del__`): CPython runs it before the cycle collector clears the cycle (PEP 442), so it tears the transport down there -- through the internal teardown, which, unlike `close()`, does not refuse inside a callback (#207), so a GC firing it while another transport's callback is on the stack does not leave the crash -- and the destructor's `onLogout` then reaches a live application. The cycle is collected with no leak, Python's ordered finalization doing what Ruby's unordered finalizers cannot; an initiator is not finalized. **Java** needs neither a pin nor a finalizer: unlike Ruby's, its application object stays reachable while the acceptor's finalizer runs, since the acceptor holds a strong reference to it, so only the two native deletes are unordered -- the application's finalizer could free the C++ director before the acceptor's destructor logged out through it. A use count on the application proxy orders them: each transport retains the application when constructed and releases it after its own native delete, and the application's native delete waits until the last release, so the destructor reaches a live director. Collected with no leak, like Python, and with no acceptor gating, since the count roots nothing; an initiator retains the application too but its destructor logs no one out. The derived proxies wait the same way, `SynchronizedApplication` and `NullApplication`, whose generated `delete()` had freed the native object before it reached the count; and a `SynchronizedApplication` counts as a user of the application it wraps until its own native delete (#223)

### Latency
- **GroupArena**: Per-message bump-pointer arena for the groups a message gets through `addGroup()` or a copy: building or copying a message with repeating groups takes each `Group` object from the arena instead of `new`/`delete` (its field vector still allocates). 32 slots of 128 bytes (4 KB), allocated on first use and bulk-reset on `clear()`. Parsing does not use it: `setString()` allocates each group with `new`, and moving those onto the arena measured at no more than about 4% of a QuoteRequest parse, which did not justify the risk (#52).
- **Move-semantic appendField**: Eliminates one string copy per field during message deserialization
- **Sorted-check guard**: `sortFields()` skips redundant `std::sort` for well-ordered messages
- **Group slicing fix**: Virtual `cloneInto()` preserves `Group::m_field`/`m_delim` during copy — `addGroup` and copy constructor previously sliced to `FieldMap`
- **Groups in a `std::flat_map`**: `FieldMap::Groups` is a `std::flat_map` rather than a `std::map` (`02f84c2d`)
- **Component index per dictionary load** (`DataDictionary.cpp`): each component reference is looked up in a name index built once per load, not by an XPath query from the document root. A FIX 5.0 SP2 load made 36,605 of those queries over 725 components; it now takes 0.32 s in a Release build rather than 1.42 s, and the result is identical (#87)

#### Benchmark baseline

To compare a change against its base, run `./ptgate.sh <base commit>` from `test/` after a Release
build: it builds the base's `pt` in a temporary worktree, runs the two alternately, pinned, and
`ptcompare.py` fails if a benchmark of 0.2 µs or more is over 10% slower in two pairs of runs. Two
pairs that agree decide, and a third is run only where the first two disagree (#406). CI runs it on
pull requests and manual runs (#93). A benchmark that one thread runs is judged by its cost in
cycles, which `pt` prints beside its time where the kernel lets it count them
(`perf_event_paranoid` 2 or below): the processor's clock drops as other cores are busy, and the same
code then takes longer, 9% with two of them busy on the machine it was measured on and 15% with three
(#318). The benchmarks of whole sessions are judged by time, and only between runs that had the
machine to themselves: `pt` prints how many CPUs other programs kept busy (`others`), and where that
is half of one or more the pair doesn't count for them. Another is run instead, and if five pairs are
not enough, the comparison ends as inconclusive. So it still needs a quiet machine, also because a
program on the other half of `pt`'s own core doubles the cycles too.

`pt` sends from one thread. `ptsenders`, built beside it, measures several threads sending on one
session (#184). It is open loop: each sender follows its own schedule, and a message's delay counts
from when it was due, so a stalled sender cannot hide behind its own stall. It prints `send()`'s
duration, end-to-end latency to the peer's `fromApp`, and the time per message:

```bash
# Two senders, each every 100 μs on average, with queued writes and both connection threads spinning.
./lib/ptsenders -p 54325 -s 2 -c 50000 -g 100 -q -b -r
```

Without `-q`, `-b` or `-r`, the matching setting is off; `-g 0` is flat out and `-f <dir>` adds a
`FileStore`. Like `pt` it judges nothing, so run it on a quiet machine and compare the runs yourself.
Senders spin between messages, so each needs a CPU, as does each spinning connection thread: past
the machine's physical cores it measures the scheduler. `ptgate` does not run it, since it pins three
CPUs.

Captured at `c150d178` (2026-10-23) with `./pt -p <port> -c 100000 -r 9`, pinned via `taskset -c
1,2,3` on an Intel i7-6820HQ (4C/8T, `performance` governor), Release build, GCC 15. Each capture is
the median of nine runs after a discarded warm-up, and started once the 1-minute load average was
below 0.20 (0.17 both times): a fixed settle is not enough after a parallel build, and starting warm
inflates every number in a run by several percent — a third capture that began at 2.22 read about 8%
slower on every row and was discarded. **cv** is the larger of the two captures' coefficients of
variation across their nine runs. Two captures were taken two hours apart because one is not enough:
most rows agree within a few percent, but the group-heavy parse rows moved by about 5% between them
(Deserialize QuoteRequest 4.980 then 5.255 μs) while each capture's own cv was about 2%. A difference
between captures smaller than that is not resolvable on this machine.

| Operation | Capture 1 (μs) | Capture 2 (μs) | cv | vs `2c9ed23a` |
|---|---|---|---|---|
| Deserialize Heartbeat | 0.216 | 0.215 | 4.1% | +5.3% |
| Deserialize NewOrderSingle | 0.560 | 0.559 | 4.0% | +1.2% |
| Deserialize QuoteRequest (10 groups) | 4.980 | 5.255 | 2.1% | −2.4% |
| Serialize QuoteRequest | 1.317 | 1.385 | 10.2% | +0.1% |
| Read fields from QuoteRequest | 2.163 | 2.239 | 3.7% | +6.9% |
| Create NewOrderSingle | 0.369 | 0.368 | 3.0% | — |
| Store NewOrderSingle | 4.196 | 4.408 | 1.9% | — |
| Socket streaming NOS | 2.756 | 2.902 | 4.3% | — |
| ThreadedSocket streaming NOS | 2.740 | 2.882 | 4.5% | — |
| Socket round trip, one in flight | 35.683 | 35.363 | 3.5% | — |
| ThreadedSocket round trip, one in flight | 34.721 | 33.318 | 2.2% | — |

**The streaming rows** are `pt`'s "Sending/Receiving NewOrderSingle/ExecutionReports" benchmarks. They
send every message before waiting for any, so they measure throughput, and run with `SocketNodelay=N`
so they compare across releases; the default has been `Y` since #150, which costs a stream like this
one its Nagle coalescing. **The round-trip rows** keep one order in flight: send, wait for the
server's echo, send the next, with `SocketNodelay` at its default. Most of their ~35 μs is two
blocking-socket wakeups per trip on this machine; `pt` also prints their p99, about 60–70 μs.
Both kinds now run non-stop sessions (`NonStopSession=Y`). They were daily sessions, which reset at
00:00 UTC and drop the message in hand, so a `pt` running then waited for ever (#186). A daily
session also checks the time on every message it receives, about 42 ns by a probe here, so these
rows read about 1.5% faster than the captures above (one message received per streamed order) and
the round trips about 0.2% (two per trip). And all passes of such a row now share one connection;
each used to make its own (#406). With `SocketNodelay=N` a connection's first burst waits once for a
delayed acknowledgement, about 40 ms, which every pass of a streaming row included: at `-c 100000`
those two rows read about 0.4 μs less than the captures above.

**Before `c658c6f2` and `c150d178` the Store and streaming rows measured `pt`, not the engine.** The
streaming benchmarks polled for the last message every 100 ms and stopped the clock at the poll, so
each run carried up to 100 ms of sleep: 3.44 μs in the previous table, 2.75–2.90 μs here, with no
engine change between them. The store benchmark incremented its sequence number twice per message, so
it timed 100,000 iterations that stored 50,000 messages: 2.24 μs then, 4.2–4.4 μs per message now.
Those rows have no drift figure, because `2c9ed23a`'s numbers came from the old `pt`.

**The last column is drift, not a measurement.** It compares the mean of the two captures with a
single capture taken at `2c9ed23a`, in another session. It spans many changes and cannot be
attributed to any of them, and `pt` built at `2c9ed23a` exits non-zero partway through its run here,
so the two cannot be alternated now. The controlled comparison for the #149 latency work is CI run
39733737504, `ptgate` against 4.3.0 (`41ec3246`) on a quiet machine, two alternating pairs: Store
NewOrderSingle −65.8% and −65.8%, Socket streaming −37.6% and −38.2%, ThreadedSocket streaming −11.9%
and −11.1%, Create NewOrderSingle −15.2% and −19.7%, Deserialize QuoteRequest −5.3% and −5.1%, and
nothing slower by over 10% in both pairs. `ptgate` runs each commit's own `pt`, and both commits there
predate the fixes above: the store ratio holds, since both sides stored every other message, but the
streaming ratios understate the change, since the same poll overshoot was added to both sides.

**Serialize QuoteRequest rose from 0.945 μs** when `63c5c066` removed `FieldBase`'s cache of the
encoded field. That benchmark calls `toString()` in a loop over one unmodified message, so it used
to measure a cache hit after the first iteration. The engine has no such path — `Session::sendRaw`
serialises each message once and hands that one string to both `persist()` and `send()`.

Message pooling, measured in the same process as reusing one `Message` across `setString()` calls
versus constructing a new one each time. Both sides parse with the FIX 4.2 data dictionary; before
`ed9178c6` the unpooled rows had no dictionary, built no repeating groups, and so credited pooling
with the cost of group construction (#52). From the two captures above (capture 1 / capture 2). Since
#167 the engine itself parses inbound messages into a reused `Message`.

| Operation | Unpooled (μs) | Pooled (μs) | Delta (means) |
|---|---|---|---|
| Heartbeat | 0.315 / 0.336 | 0.216 / 0.215 | −34% |
| NewOrderSingle | 0.654 / 0.673 | 0.560 / 0.559 | −16% |
| QuoteRequest (10 groups) | 5.177 / 5.730 | 4.980 / 5.255 | −6% |

Read these as indicative, not as guarantees. What reuse saves is constructing the `Message` and
regrowing its field vectors on every parse: about 0.11 μs on Heartbeat, a third of its parse, and
0.10 μs on NewOrderSingle. Repeating groups are allocated afresh on every parse either way, so pooling
saves nothing per group. QuoteRequest's −6% is inside the 5–10% its two captures differ by, and
resolves nothing.

These figures are absolute, not a comparison against upstream: the previous table's upstream column
was measured on different hardware with unrecorded methodology and could not be reproduced here. It
remains in git history.

### OpenSSL 3.0
- **DH/ECDH**: Auto-negotiation via `SSL_CTX_set_dh_auto` on OpenSSL 3.0+ — eliminates all `DH_new`/`EC_KEY_new_by_curve_name` deprecation warnings
- **ERR_load_BIO_strings**: Removed (no-op since OpenSSL 1.1.0)
- Legacy DH parameter code guarded with `OPENSSL_VERSION_NUMBER < 0x30000000L`

### FIX protocol
- **SequenceReset-GapFill**: Allow `NewSeqNo < ExpectedTargetNum` when `GapFillFlag=Y`, per FIX spec (was incorrectly rejected)
- **Queued messages a SequenceReset skips over are discarded**, in GapFill mode (`9c2865b9`) and in Reset mode (#8, `73f1c5a5`), instead of staying in the queue for good
- **Embedded SOH**: a message whose field value is cut short by an embedded SOH is rejected with a session-level Reject naming the field, instead of being dropped as garbled (`26aa506c`)
- **Out-of-order repeating group members**: rejected with the misplaced member named, instead of a misleading diagnosis (`74fe9320`)
- **FIX 4.2 QuoteAcknowledgement**: uses QuoteStatus (297), as `FIX42.xml` requires, instead of tag 1865, which FIX 4.2 does not define (`25b23432`)
- **A session whose StartTime equals its EndTime starts anew at that time** (#371): with both at 17:00:00 it reset its sequence numbers at 00:00 and not at 17:00, because two moments were taken as one session period if they had the same date. A period is now known by the date it started on. With 00:00:00 for both nothing changes.
- **A time of day has no date** (#373): seconds added to a `UtcTimeOnly` or `LocalTimeOnly` past midnight carried into a date that these classes do not have, so the result was later than every time of day, and a `TimeRange` with a calculated end stopped at 00:00. In Python `t += 2` left `None` in `t`, for all time and date classes, and the object was never freed
- **The bindings know every type a script needs** (#374): in Python and Ruby `message.getSessionID()` gave an object that a script could not read, and `setSessionID()` refused a `SessionID`, since SWIG read `Message.h` before it knew the class. `identifyType()`, `Message.toApplVerID()` and `toBeginString()` give text now, in Java too, and `getTimeT()` a number in Python and Java. Each such object was lost, and wrote a line to a Python program's stdout
- **Times are compared by value in the bindings** (#375): in Python, Ruby and Java two objects for the same moment were unequal, and none could be put in order. In Java the same goes for fields, which are equal now if tag and value are. A time or field that is used as a key must not be changed
- **A script that gives no time gets an exception** (#411): `UtcTimeStamp(None)`, its five relatives, `FieldMap(None)` and `Group(453, 448, None)` ended a Python program with a segmentation fault, `nil` a Ruby one and a `null` with a cast the JVM, since C++ reads what such a pointer points at without asking. `getTmUtc()` gives a `Tm` whose parts a script can read, and which is freed: 64 bytes a call were lost. `begin()` and `end()` of `FieldMap` and `Dictionary` are no longer wrapped, since no script can use a C++ iterator
- **`getTmUtc()` knows the day of the week and of the year** (#413): `tm_wday` and `tm_yday` were 0, Sunday and the first day, whatever the date was
- **A settings file is read to its end or not at all** (#372): the reader took a line of 1,024 characters or more, and a read that failed, for the end of the file, so the settings and sessions behind it were gone without an error. `[SESSION] # second` was not taken as a heading either, and the settings that followed overwrote those of the session before. A line that begins with `[` and is no heading is now refused with its number, and so is a second `[DEFAULT]`, which was ignored. A variable with a name of one letter is now found at the end of a value too
- **Each day setting is read on its own** (#353): `LogoutDay` was ignored unless `LogonDay` was set too, so a week-long session that was to log out on Thursday did so on Friday, and `EndDay` without `StartDay`, which has an error of its own, quietly gave a daily session. `LogonDay` and `LogoutDay` now default to `StartDay` and `EndDay` one by one, and a misspelt day is refused by name. With one weekday for both days, an `EndTime` after `StartTime` was ignored too and the session ran all week; that is refused now, and so is such a `LogoutTime`. The `...UseConnectionPool` settings had the same gap: a value other than `Y` or `N` meant `N`, and a store factory made from a `Dictionary` never read the setting
- **A non-stop session keeps its store across a restart** (#292): `SessionFactory` told a session that it is non-stop only once it was made, and the constructor had by then reset a store from an earlier UTC day. So a `NonStopSession=Y` session restarted on a later day began again at MsgSeqNum 1, which its counterparty refuses, and had lost its stored messages. A new `Session` constructor takes the flag
- **Logon reset after verification**: `ResetSeqNumFlag=Y` and `ResetOnLogon` reset the sequence numbers only once `verify()` — and the application's `fromAdmin` — has accepted the Logon, and a reset or `setNextTargetMsgSeqNum` also clears the inbound queue and resend range (GHSA-jg3m-mc7p-8mww, `389a9d38`)
- **No reject before logon**: the string-reason `generateReject` refuses to send while not logged on, like the int-reason one, and formats Text the same way (GHSA-fgwx-rgmv-2fgh, `1ba01631`)
- **Nothing but a Logon before the logon** (GHSA-w37h-r2j4-pv92, `59bfc1df`): `Session` decided what it could take by flags that say what it has sent or been asked, and acted on parts of a message before it decided. A peer that had not logged on could deliver application messages, be sent stored ones, move the sequence numbers or end the process. The session now decides first, by whether its counterparty has logged on; it logs a message it refuses and closes the connection
- **A resetting Logon's number checked before the reset** (GHSA-r3vw-v9c7-cv5f, `e8c3d33e`): it was checked after it, where a refusal threw an exception that nothing caught, which ended the process. A refused one now changes nothing. An exception that `fromAdmin()` throws for a Logout in another BeginString is logged, and costs only that connection
- **What a Logon carries is read before it changes anything** (GHSA-vph7-89v6-883g, `da23896c`): a session without a data dictionary took over a Logon's `HeartBtInt` as text. Its next timer call read it as a number, and for one that is no 32-bit integer that threw an exception that nothing caught, which ended the process. Each field a session takes over from a Logon is now read first, so one that cannot be read costs the connection and nothing else. The count of a repeating group is read the same way, whatever type a data dictionary of your own gives it
- **A negative HeartBtInt is refused** (#361): a session took a counterparty's negative interval over, and its next timer check then ended the connection. An initiator kept it: after one such Logon with `ResetSeqNumFlag=Y` every connection ended at once, until the program was started again. Such a Logon now gets a Reject, as one does whose interval cannot be read
- **Each connection of an initiator begins with its own HeartBtInt** (#404): a Logon by which the counterparty resets the sequence numbers unasked sets the interval of its connection. The initiator kept it for all later ones: after a `HeartBtInt` of 0 it had no heartbeats, and never noticed a silent counterparty, until the program was started again
- **A resend needs no order that the data dictionary lacks** (GHSA-8c8f-5pv2-84fc, `8828315b`): with `PreserveMessageFieldsOrder=Y` a session looks up how the fields of each message it resends are ordered, and `DataDictionary::getMessageOrderedFields()` throws for a type the dictionary does not define. Nothing caught that, so an ordinary ResendRequest ended the process: on FIXT any that covered an administrative message, because those were looked up in the application's dictionary, and on FIX 4.x one that covered a type of the application's own. A FIXT session now looks its administrative messages up in its own dictionary, and the fields of a type without an order are sorted by tag, as they are without the setting
- **A message without a MsgType is only ignored** (GHSA-xhr2-c7x2-r9r8, `745de102`): with `ValidateLengthAndChecksum=N` nothing checks that a message has one. `Session::next()` threw for its absence, and the handler then read the MsgType again, to see whether the message was a Logon. That second exception left `next()` and ended the process. Such a message is now logged and ignored, as it is with the check on
- **`Message::toXML()` keeps a value in its CDATA section** (GHSA-pjpr-q275-wghx, `ddede86a`): a value that holds the section's end marker ended it early, and a parser read the rest as markup. Such a value is now split over two sections, which a parser joins again. The names that come from a data dictionary are escaped too
- **Canonical field metrics**: a field parsed from a non-canonical tag carries the length and checksum of what `appendTo()` writes, so copies of it serialise consistently (GHSA-4459-9vwq-69r6, `1d9a6fcd`)
- **FIXT business rejects**: a BusinessMessageReject names the rejected message's version in RefApplVerID (1130), sent only when the reject goes out as FIX 5.0 SP1 or later, which define it; upstream puts DefaultApplVerID (1137), a Logon field, in its body, and a validating counterparty refuses the reject (#173; upstream's #387 was closed as not planned)
- **SQL stores**: `MySQLStore` and `PostgreSQLStore` escape the message in their UPDATE fallback as in the INSERT (GHSA-ghf2-fj46-jv6p, `4a9628ac`)
- **Database values prepared on their connection** (GHSA-jfjx-j4gx-h3fm, `f293fe26`): the database stores and logs escaped text without knowing how the server reads a string, so with some server settings the text of a message could add to the statement. The MySQL and PostgreSQL classes escape on the connection that sends the statement, and the ODBC ones hand the text to the driver as a parameter
- **Database logs keep every message** (GHSA-fm48-pp7q-jcrj, `c4f8ab22`): `PostgreSQLLog` and `OdbcLog` lost the row of a message holding bytes that the database's encoding does not allow, and cut one short at a NUL. They write such bytes as `\x` and two hex digits; `doc/html/generating_databases.html` gives the format
- **A refused query keeps its connection** (#322): `PostgreSQLConnection` and `OdbcConnection` answered every failed query with a new connection and then sent the query again, so a log whose user lacked a grant made a new connection for every message, on the thread that logs. They now remake the connection only when it is lost. A query that the server refused is sent again on the same connection, as on MySQL, because a refusal can pass: a deadlock's victim or a lock's timeout
- **A database log says that it loses rows** (#321): `MySQLLog`, `PostgreSQLLog` and `OdbcLog` never looked at whether a row had been written, so a missing grant or a full disk lost every row without a word. A log now reports its first lost row on `stderr` at once, with the server's reason, then at most one line a minute with the number lost since, and one line when it writes rows again
- **A database log that cannot connect leaves nothing behind** (#358): `MySQLLog`, `PostgreSQLLog` and `OdbcLog` made their `SessionID` before they connected, and a refused connection left it behind, 238 bytes or more a time. No sanitizer build had compiled the database backends. CI's two do now, and run their test cases
- **A database store is reset whole or not at all** (#324): `reset()` deleted the session's messages and then set its numbers, each statement committed by itself. A failure in between left a session with its old numbers and no messages, so a later ResendRequest was answered with gap fills. Both statements are now one transaction, which is repeated whole if the connection was lost
- **An unexpected exception ends one connection, not the process** (#360): what no handler of `Session::next()` expected left it on a transport's thread, where nothing catches it, and every session ended with the process. GHSA-vph7-89v6-883g and GHSA-r3vw-v9c7-cv5f were two ways to that; each was fixed at its cause. Such an exception, from the engine or from an application's callback, is now written to the session's log as "Unexpected error", the connection is ended and the message is not counted. The callbacks that run outside `next()`, when a connection comes or goes, are contained in the same way (#364). Only FIX's own exceptions are contained: any other from a callback still ends the process.
- **A store that fails keeps its numbers** (GHSA-4w83-2jpp-wx36, `c7285f81`): a store's `refresh()` and `reset()` either work, or throw `IOException` and leave the numbers as they were, a rule that `MessageStore.h` now states. `Session::setResponder()` turns a connection down when the store fails, where the exception used to end the process
- **Sequence numbers keep their 64 bits** (#344): they are 64 bits wide in the engine and the stores, but a ResendRequest's BeginSeqNo passed through an `int`, so from 2,147,483,648 on it asked for the wrong messages, again with every message that arrived beyond the gap. The HTTP control panel's session page showed and set such a number wrong, and the Python and Ruby fields that hold one, `MsgSeqNum` among them, refused it. So did the dictionaries of FIX 4.0, 4.1 and 4.2, which called these fields `INT`: with `UseDataDictionary=Y` a session rejected every message numbered above 2,147,483,647
- **IDs of any length in FIX 4.0** (#346): FIX 4.0 calls ExecID and seven other IDs `int` and sets no limit, and its dictionary held them to 32 bits, so with `UseDataDictionary=Y` a session rejected a message whose ID was above 2,147,483,647. They are text in `spec/FIX40.xml` now, as in `FIX41.xml`
- **A `MemoryStore` resend misses nothing** (#305): `MemoryStore::get()` began a range at the message stored at its first number, so a range that began below the first stored message, or in a gap, came back empty, whatever it held further on. A session's store begins above 1 once the application has moved the next sender number on with `setNextSenderMsgSeqNum()`, and a ResendRequest beginning below it was answered with a single SequenceReset-GapFill over the whole range: the counterparty never received the messages the session held, application messages included. `get()` now returns every message stored in the range, as `FileStore` and the database stores do
- **`FileStore` returns a stored message whole** (#312): `FileStore::get()` assigned what it had read as a C string, so a message with a NUL in it, which a data field such as RawData (96) may hold, came back cut at the first. The cut message does not parse, and a ResendRequest whose range covered one was not answered at all: neither that message nor any other in the range was sent, nor a gap fill. `set()` always stored all of it, so the messages in an existing store come back whole too. A size of -1 in the header file used to write past the read buffer; an entry that the body file cannot hold gives no message (#317)
- **Damage to a `FileStore`'s header file costs only the entry it hits** (#314): the header file is the store's index, `number,offset,size ` for each message. A power loss can leave NULs at its end, as on ext4 after an ordinary append, or half an entry, and a write that fails part-way, on a full disk for instance, leaves half an entry. The next entry was appended straight onto that, and reading stopped at the first thing that was not an entry, so after the next start every message stored since was missing, and a ResendRequest for them was answered with a gap fill. What is damaged is now skipped, which also finds the messages in stores that an earlier version has damaged this way, and a store never runs on from half an entry: it puts `! ` between the two. A file without damage stays as it was; an earlier version stops reading at the mark, as it does at what comes before it
- **A stored message that is lost or damaged costs a resend only itself** (#317): one message that the store could not read, or that did not parse, ended the whole answer to a ResendRequest, so the counterparty's gap stayed open until the session was reset. A power loss can leave a `FileStore` like that without `FileStoreSync=Y`: its index names a message whose bytes never reached the disk, and later messages then take their place. `FileStore` now gives no message for an entry that lies outside its body file, and still throws for one that is there and cannot be read. The session takes each message by the number it carries, once, and fills the numbers it does not get as a gap, saying in the event log which they are. Such a gap fill at the end of the range now begins where the counterparty is; after an administrative message it began at the start of the range, and was ignored
- **A resend asked for from 0 begins at the first message** (#349): a ResendRequest with BeginSeqNo (7) = 0, or a Logon with NextExpectedMsgSeqNum (789) = 0, was answered with a gap fill without a MsgSeqNum if the session had a `FileStore`, and with one that took the next new number under `PersistMessages=N`. Either is now answered like a request from 1
- **A message received counts only if it is the one expected** (#384, #381): a Logout or a Reject moved the number expected on whatever its own number was, and so did an application message without a CompID and one with another BeginString. While messages were missing, the first of them was taken for received: after a Logout the next logon asked for the ones behind it only, and after the others it was dropped as a duplicate when the resend brought it. A message was also counted after its own callback had reset the session, by `reset()` or by `disconnect()` with `ResetOnDisconnect=Y`; the session then expected 2, and on a threaded transport it refused the counterparty's next Logon. A number that the application sets in a callback with `setNextTargetMsgSeqNum()` now stays what it set.
- **A message without a MsgSeqNum ends the connection** (#394): with a data dictionary a session ignored a message whose MsgSeqNum (34) was missing or no number, and told its counterparty nothing, or for a Logon or SequenceReset without the field sent a Reject that could not name the message. If the counterparty had counted it, the gap could never be filled: the application got none of the messages after it, and the session ended with "Timed out waiting for heartbeat", at every logon. Without a data dictionary most of them ended the connection without a word, while a ResendRequest was served and a SequenceReset carried out. The session now sends a Logout that says "MsgSeqNum missing" or "MsgSeqNum is not a number" and disconnects, as the FIX session protocol asks; before a Logon it only disconnects

### Build system
- **C++23**: Minimum standard raised from C++17; `CMAKE_CXX_STANDARD_REQUIRED=ON`. The code uses `std::flat_map` and `std::move_only_function`, so it needs GCC 15
- **CMake only**: the autotools build was retired (`3d832348`)
- **Linux only**: the Windows-specific sources, the MSVC precompiled header and their build wiring were removed (`4604c72d`, `6ff4a20f`)
- **Reformatted**: the whole tree follows `.clang-format` (BSD/Allman braces, 4-space indent, 120 columns), so upstream patches do not apply textually and are ported by hand (`7e48e4ff`, `98339fae`)
- **CMake 3.31**: Minimum version raised from 3.5
- **Conditional compilation**: MySQL, PostgreSQL, ODBC sources now conditionally compiled (matching SSL pattern) — no longer requires database headers when features are disabled
- **TBB allocator**: New `ENABLE_TBB_ALLOCATOR` CMake option with automatic `tbbmalloc` link dependency; the choice is recorded in the installed `QuickFIXBuildConfig.h`, so a consumer compiles against the library's allocator (`3a112309`)
- **Package files**: `cmake --install` ships a CMake package config (`quickfix::quickfix`) and a pkg-config file, `dudleylane-quickfix.pc` (`a19da887`)
- **HAVE_ODBC**: Moved from `add_definitions()` to `cmake_config.h.in` for consistency with MySQL/PostgreSQL
- **Removed**: Dead AIX/Solaris platform code, duplicate `configure_file` call
- **Generated code**: `spec/generate.sh` reproduces the checked-in tree (`d0214a62`), and the generated `FixFields.h` and `FixFieldNumbers.h` restore a caller's `ReplaceText` macro instead of losing it (`52d7a4f7`)
- **Bindings**: the Python and Ruby bindings build again from the current headers, and CI builds and tests both (`4cb3d655`, `68bb468f`, `d0ff75c7`, `96abec8a`) -- every transport, the threaded SSL ones since #139. An `Application`, `LogFactory` or `Log` can be written in Python or Ruby; a `MessageStore` or `MessageStoreFactory` cannot: only those three are SWIG directors, so subclassing a store fails (Python: the class is abstract; Ruby: no allocator). Use `FileStoreFactory`, `MemoryStoreFactory`, `NullStoreFactory` or a database factory (#140)
- **Java binding** (#148): SWIG-generated, like the Python and Ruby ones, over the same `src/quickfix.i`, in package `com.dudleylane.quickfix`, plus a class per field and per message generated from `spec/` (`spec/GeneratorJava.rb`). Upstream's hand-written JNI binding was dropped in 1.13.0; this is not a revival of it, and is not compatible with QuickFIX/J, whose package names it avoids. See [The Java binding](#the-java-binding)
- **Library `libdudleylane-quickfix.so.5`**: the fork has changed the layout of exported classes (`FieldBase`, `Message`), so a binary built against upstream must not load this library. Upstream's is `libquickfix.so`, and so was this one until #330, with sonames from 18 on. Upstream's autotools build uses `libquickfix.so.18` too, and where both were installed, a program could load the wrong one (#51). 1.0.0 changed the layout of `Parser`, `Session` and the connection classes again, 2.0.0 that of `Acceptor` and the threaded acceptors, 3.0.0 changed no layout but the callback contract (`toApp` and `toAdmin` no longer see `MsgSeqNum`, #73), 4.0.0 no layout but what `message_order` stores, which its inline comparison reads (#86), and 5.0.0 the layout of the transports, the connection classes, `FileStore` and the PostgreSQL and ODBC classes, so a binary built against an earlier major must be rebuilt. Any layout change to an exported class, or a change to the callback contract, bumps the major version in `project()` (top-level `CMakeLists.txt`), the one place the version is set — the soname, `QuickFIXVersion.h` and the Python module all take it from there

## Supported Platforms

**Linux only.** CentOS Stream 10 / RHEL 10 is what CI builds and tests; other distributions with a
new enough toolchain should work but are not verified.

Windows and macOS support has been removed: the `WIN32` socket monitor, the MSVC shims, the `.bat`
runners, the `stdafx` precompiled-header shim and the Windows-only `atrun` supervisor are all gone.
A few inline `_MSC_VER` guards remain in shared sources; they are inert here and not maintained.

## Prerequisites

- **GCC 15+**. `FieldMap.h` uses `std::flat_map`, which GCC 14's standard library does not ship.
- CMake 3.31+, and Ninja for the CI-equivalent build
- Optional: OpenSSL (for SSL/TLS support)
- Optional: MySQL, PostgreSQL, or ODBC (for database message stores)
- Optional: TBB (for scalable allocator)

## Building with CMake

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DHAVE_SSL=ON
cmake --build build -j$(nproc)
sudo cmake --install build
```

Always configure with `-DHAVE_SSL=ON` or `-DHAVE_SSL=OFF` as you intend: configure rewrites the
tracked `src/C++/config.h` from it. A program built against an SSL-enabled install can include the
SSL headers without defining `HAVE_SSL` itself; the generated `QuickFIXBuildConfig.h` records the
choice (#63).

### CMake Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `HAVE_SSL` | OFF | Enable SSL/TLS support (requires OpenSSL) |
| `HAVE_MYSQL` | OFF | Enable MySQL message store/log |
| `HAVE_POSTGRESQL` | OFF | Enable PostgreSQL message store/log |
| `HAVE_ODBC` | OFF | Enable ODBC message store/log |
| `HAVE_PYTHON3` | OFF | Build Python 3 bindings |
| `HAVE_RUBY` | OFF | Build the Ruby binding into `lib/ruby/`, and install it into Ruby's site directories (#118) |
| `HAVE_JAVA` | OFF | Build the Java binding into `lib/java/` -- `libquickfixjava.so` and `quickfix.jar` -- and install them into `lib` and `share/java`; needs a JDK 21 (#148) |
| `QUICKFIX_PYTHON3_INSTALL_DIR` | the interpreter's `site-packages` for the prefix | Where `cmake --install` puts the Python module, relative to the prefix; the Ruby module installs with `src/ruby/install.sh` (#108) |
| `ENABLE_TBB_ALLOCATOR` | OFF | Use TBB scalable allocator for internal containers |
| `QUICKFIX_SHARED_LIBS` | ON | Build shared libraries |
| `QUICKFIX_EXAMPLES` | ON | Build example applications |
| `QUICKFIX_TESTS` | ON | Build tests |

### Example: SSL + TBB allocator

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DHAVE_SSL=ON \
  -DENABLE_TBB_ALLOCATOR=ON
cmake --build build -j$(nproc)
```

Programs built against the installed headers get the matching allocator from the generated
`QuickFIXBuildConfig.h`; don't define `ENABLE_TBB_ALLOCATOR` yourself.

### Using the installed library

`cmake --install` ships a CMake package and a pkg-config file. The headers need C++23.

```cmake
find_package(quickfix 5 CONFIG REQUIRED)   # any 5.x: the major version is the soname
target_link_libraries(app PRIVATE quickfix::quickfix)
```

```bash
g++ -std=c++23 app.cpp $(pkg-config --cflags --libs dudleylane-quickfix)
```

`cmake --install` puts `dudleylane-quickfix.pc` in `<prefix>/lib/pkgconfig`, and the library in
`<prefix>/lib`. The old names still work, `quickfix` for pkg-config and `-lquickfix`, but the first has no
version to require.
Under `/usr/local` neither is on every distribution's default search path -- RHEL's pkg-config looks
only in `/usr/lib64/pkgconfig` and `/usr/share/pkgconfig` -- so set
`PKG_CONFIG_PATH=/usr/local/lib/pkgconfig`, and run `sudo ldconfig` (with `/usr/local/lib` in
`/etc/ld.so.conf.d/`) or set `LD_LIBRARY_PATH` for the program to find the library.

A project that adds this tree with `add_subdirectory` or `FetchContent` links `quickfix::quickfix`
too; the target makes its headers available in the tree before anything that links it compiles
(#48). Keep `/usr/local/include` or another installed copy of quickfix off that project's include
path ahead of it, or the compiler can take an installed header that does not match the library it
links.

### The Java binding

`-DHAVE_JAVA=ON` builds `lib/java/libquickfixjava.so` and `lib/java/quickfix.jar` (Java 21, package
`com.dudleylane.quickfix`). Put the jar on the class path and the library on `java.library.path`, or name
the library file with `-Dcom.dudleylane.quickfix.library=<path>`. `src/java/test-java.sh` runs the suite.
In `src/java/examples`, package `com.dudleylane.quickfix.examples`, `Executor` is `examples/executor` in Java,
`ordermatch` is `examples/ordermatch`, and `banzai` is Banzai, a trading client with a Swing window: upstream's
`tradeclientgui`, which it removed in 2023, on this binding. `bin/run_executor_java.sh`,
`bin/run_ordermatch_java.sh` and `bin/run_banzai.sh` run them, and `test-java.sh` compiles and tests all three,
Banzai's window headless, never shown.

```java
import com.dudleylane.quickfix.*;
import com.dudleylane.quickfix.field.*;

class Orders extends Application {
    @Override public void fromApp(Message message, SessionID id) {
        var order = com.dudleylane.quickfix.fix44.NewOrderSingle.view(message);  // no copy
        if (Side.get(order) == Side.BUY && Price.get(order) > 100.0) { ... }
    }
    ...
}

try (var acceptor = new ThreadedSocketAcceptor(new Orders(), new MemoryStoreFactory(), settings)) {
    acceptor.start();
    ...
}
```

- **Fields are plain values.** Each tag is a class in `com.dudleylane.quickfix.field` with its number
  (`Side.FIELD`), its enum values as constants of its type (`Side.BUY` is `'1'`), and static `get`, `set`
  and `isSet` over any `FieldMap` -- a message, its header, a group. They write and read the engine's
  strings directly, converted in Java; there is no native object per field, which measured 2.3-2.7x
  slower. A value that does not convert is `IncorrectDataFormat` naming the tag.
- **Messages and groups** are generated per version (`com.dudleylane.quickfix.fix44.NewOrderSingle`). A
  message's groups come from its factories, `NewOrderSingle.newNoPartyIDs()`, which return the right
  class for that message: a version's groups are shared by its messages, in `<version>.group`.
- **A callback's `Message` is the engine's, valid only until the callback returns.** The engine reuses
  it for the next message (#167). `view` reads it in place; keep a copy (`new Message(message)`), never the
  argument itself.
- **A `SessionID` is a value.** Two naming the same session are `equals`, with equal `hashCode`s, so it works
  as a map key. The one a callback is handed, or `Session.getSessionID()` returns, can be kept: it stays valid
  after the callback returns and after the transport is closed. It is the binding's one copy of that session's
  ID, shared by every `SessionID` handed out for it, so it cannot change: `fromString` throws
  `UnsupportedOperationException` for it, and every `SessionID`'s getters return copies. It compared by identity,
  and was a view of the session's own ID, freed with the transport (#190). The Python and Ruby bindings compare
  by value too (`==` and `hash`, and `eql?` in Ruby), and hand out the application's own copy (#193).
- **Exceptions are unchecked**, `FIXException` and its subclasses, mirroring the engine's. The ones a
  callback may throw to the engine -- `FieldNotFound`, `IncorrectTagValue` and `IncorrectDataFormat`
  from `fromApp` or `fromAdmin`, `UnsupportedMessageType` from `fromApp`, `RejectLogon` from `fromAdmin`,
  `DoNotSend` from `toApp` -- are answered as for a C++ application. Any other exception from a callback, a `Log` or a `LogFactory`
  prints its stack trace and ends the process with status 1, as in the Python and Ruby bindings: the engine
  cannot continue a callback half done.
- **Transports keep what they were made with and are `AutoCloseable`.** `close()` stops the transport and
  frees it, which unregisters its sessions; until then, another transport cannot take the same sessions. A
  transport engine threads may still use is never collected: it is held while a `start()` or `block()` is in
  progress, while it runs -- a refused `start()` or `block()` no longer lets go of a run another call made
  (#234) -- and after a `stop()` made in one of its callbacks, until a `stop()` or `close()` made elsewhere
  (#262). A threaded initiator's first `poll()` connects each session on a thread of its own, so it is held
  from that `poll()` until a `stop()` too (#256); a reactor transport's `poll()` runs only in the call, and a
  threaded acceptor's starts no thread. A shutdown hook stops those still held when the JVM exits, so a
  callback must not call `System.exit`: the hook would wait for the very callback that called it.
  `stop()` and `close()` may be called from any threads, the hook's included: a `stop()` waits for one
  already running (#174), and `close()` frees the transport only once no `start()`, `block()`, `poll()` or
  `stop()` is inside it, waiting for those with no timeout (`poll()` since #225). After `close()`, `stop()`
  does nothing, `poll()` returns false -- so a poll loop that races the `close()` ends -- and `start()` and
  `block()` throw. Such a race is safe but not graceful: the loop ends before the logout drain #203 and #221
  gave `poll()`, so a logged-on peer gets the Logout only if a `poll()` happens to run between the `close()`'s stop
  and its free, and is disconnected at once; for a clean logout, `stop()`, poll to false, then `close()`.
  The transport's other methods are not waited for: like a call on a C++ transport racing its
  `delete`, one must not race a `close()`, and after it one throws as on any deleted object. `delete()` frees
  at once, waiting for nothing. A callback may `stop()` its own transport: if another thread is stopping it,
  the callback's stop returns at once; if not, a threaded transport's returns once its wait for that
  callback times out, about 15 s (#261). Either way the thread the callback runs on goes on using the
  transport, which stays held, stopped, until a `stop()` or `close()` made elsewhere, which waits for that
  thread (#255), or the shutdown hook. A reactor transport's `block()` runs the callbacks on its own thread:
  a `stop()` made in one leaves the transport to `block()`, which lets it go as it returns. A callback's
  `close()`, of any transport, throws `IllegalStateException` and changes nothing (#230). Closing its own
  transport would free it under the callback's thread -- the transport's reactor or connection thread, or the
  caller's of a `Session.sendToTarget` whose `toApp` it is -- or, from a callback that `block()` or `poll()`
  delivers, wait for that call for ever. Stop it there, and close it from another thread.
- **Engine threads attach to the JVM once**, as daemons, on their first callback, and detach when they end.
- **Strings cross JNI as modified UTF-8**, which arbitrary bytes do not survive: read and write a data
  field (RawData, SecureData, XmlData) with `getFieldBytes`/`setFieldBytes`, and a whole message holding
  one with `toBytes`/`setBytes`, giving `setBytes` the dictionary so an SOH inside the data parses.
- **Times as `java.time`**: a timestamp field also has `getInstant` and `set(map, Instant)` (milliseconds, or
  finer when the value is), a date field `getDate`/`set(map, LocalDate)`, a time-of-day field
  `getTime`/`set(map, LocalTime)`, in FIX's own formats.
- **`DataDictionary` lookups** return their answer: `getFieldName(tag)`, `getValueName`, `getNameValue`
  (null when there is none), `getFieldTag(name)` (0), and `getGroupDelimiter`/`getGroupDictionary` for a
  group. The header's and trailer's groups (`NoHops`) come from the version's `Message`:
  `fix44.Message.newNoHops()`; for FIX 5 messages, from `fixt11.Message`.
- **Only `Application`, `Log` and `LogFactory` can be written in Java.** A `MessageStore` or
  `MessageStoreFactory` cannot -- they are not SWIG directors -- as in the Python and Ruby bindings (#140):
  use the engine's `FileStoreFactory`, `MemoryStoreFactory`, `NullStoreFactory` or a database one.
- **Native objects are freed by `delete()`, `close()`, or the GC's finalizer**: SWIG's proxies free theirs in
  `finalize()`, which JDK 21 deprecates for removal but still runs. On a JVM started with
  `--finalization=disabled`, an object not `delete()`d or `close()`d is never freed. An `Application`'s native
  delete waits for the transports made with it, however it is triggered: it frees the C++ director only once no
  transport still holds it, so a transport's destructor never calls into a freed one (#204). A
  `SynchronizedApplication`'s and a `NullApplication`'s wait the same way, and an application a
  `SynchronizedApplication` wraps waits for the wrapper's too (#223).
- **What the JNI boundary costs**: a `setString` from Java is 1.7 μs against 0.56 μs in C++ for a
  NewOrderSingle, almost all of it string conversion; building a 20-field message and `toString()` is
  3.1 μs. A latency-critical path is better kept in C++, with Java on the control plane.

### What a binding call returns from inside another object

In Python, Ruby and Java, such a call returns one of these, and each was once a bare view that a script could
keep past its owner and so read freed memory (#194):

- **A view that keeps its owner**: `Message.getHeader()` and `getTrailer()`, `getGroupRef` and `getGroupPtr`,
  `SessionSettings.get`, and in Java a generated message class's `view(message)`. It is the owner's object in
  place, so a write through it reaches the owner, and the owner lives as long as the view. As with a C++
  reference, a view ends when what it views is destroyed. A call through the binding that destroys it --
  `removeGroup`, `replaceGroup`, `clear` or `setString` above it, a `getGroup` into the map above it, `swap`,
  and in Java an owner's `delete()`, among others -- ends the view first, and a call through the view then raises
  as one through a deleted object does, where it read freed memory (#196). A call with no view registered pays
  one comparison for this; with views registered it walks the groups it destroys, about 15 ns a group, and in
  Ruby a call that ends a view also walks every view not yet collected. Registering a group view and ending it
  costs about 2 µs in Ruby and 0.6 µs in Java, more when several threads do so at once, and nothing measurable
  in Python; in Java, a header or trailer view of a message Java owns costs about 0.2 µs. A view of a callback's
  message is valid only until the callback returns: the engine reuses that message for the next one and frees the
  groups it parsed. The Ruby, Python and Java bindings end the callback's message proxy and every view taken from it
  -- its header, trailer, groups, views of those, and a generated class's `view()` of it -- when the callback
  returns, so one kept past it raises as a call through a deleted object does (a `NullPointerException` in Java)
  rather than reading the reused message or freed memory (#199); a view of the script's own message, which an
  outbound `toApp` or `toAdmin` aliases but is a separate object, is left untouched. To use a callback's message
  after the callback returns, keep a copy (`Message.new(message)` in Ruby, `Message(message)` in Python,
  `new Message(message)` in Java), never the proxy or a view of it. Neither the GIL in Python and Ruby nor any lock
  in Java covers a view still in use on another thread as the callback returns, so a hand-off to another thread --
  one that releases the GIL, or a Java executor or `invokeLater` -- must copy the message inside the callback rather
  than share the proxy or a view.
- **A copy** where C++ returns `const`: `getFieldRef`, `getFieldPtr`, a `SessionID`'s getters, and Java's
  `getSessions()`. Writing it changes nothing else. Java's `DataDictionary.getGroupDictionary` returns a copy
  too, though C++ returns a pointer, because a dictionary replaces a group's dictionary when it reads or adds
  that group again (#196); copying one of the largest groups takes about a millisecond, so keep the result.
  Python's `DataDictionary.getGroup(msg, field, delim, pDataDictionary)` copies the group's whole dictionary into
  `pDataDictionary`, and Ruby's `getGroup(msgType, group)` returns a `[delim, dictionary]` pair whose dictionary
  is a copy, on every call -- the same cost for the largest FIX 5.0 SP2 groups -- so keep the result rather than
  calling it per message; `isGroup` answers whether a field is a group without a copy (#200).
- **The argument itself** where that is the result: `getField(field)` and `getGroup(..., group)`, as its own
  class.
- **A view that ends with its transport**: a `Session` from `lookupSession`, `registerSession` or a transport's
  `getSession`, a transport's `getLog()`, and in Java a session's `getStore()` and `getLog()`. As in C++, it is
  valid until the transport is destroyed -- in Python and Ruby at `close()`, or when Python's last reference to it
  goes once it is not running (#241) or Ruby's exit hook runs, in Java at `close()` or `delete()` -- and the transport's destructor ends it first; a transport constructor
  that raises after making sessions, at a duplicate session or a bad setting, ends the views its application's
  `onCreate` took of them. A lookup returns `nil`, `None` or `null`, as for a session that does not exist, while
  another thread is making or destroying the session's transport, since a view handed out then could outlive it
  (GHSA-pj86-5g8j-376h). A call through an ended view raises as one through a deleted object does, where it
  read freed memory (#197). In Ruby and Java a view also keeps its transport, so the GC never collects a
  transport a view can reach. A view used on another thread while its transport is destroyed is still a use
  after free, as in C++. A log that a Python `LogFactory` made is returned as the script's own object, not a view.
  Registering a view costs about 1 µs a `lookupSession` or `getSession` call in Ruby and 0.2 µs in Java, and
  about 0.1 µs in Python; in Java it rises to a few microseconds when several threads take views at once, on the
  one lock the transport-view registry shares, so keep the `Session`, `Log` or store view rather than taking one
  per call (#202).
- **What a transport was made with**: `getApplication()` and `getMessageStoreFactory()` return the very objects
  passed to its constructor, which it keeps (#107, #110), and `getSessionSettings()` returns a copy, as Java's
  `getAllowedRemoteAddresses()` does (#197). Its store and log factories are also held from a root until its
  destructor has run, so the GC never frees them before the transport that uses them (#201). A factory that
  refers to its transport, directly or through its application, therefore keeps it, and its sessions
  registered, until that reference is cleared or, in Java, Ruby or Python, the transport is closed (#207) --
  `close()` stops the transport and deletes it at once, rather than leaving it to the collector or the exit hook.
  In a process forked while the transport ran, neither `stop()`, `close()`, the exit hook nor the collector touches it
  (#337): the two processes share its connections. For the same reason only one of them may poll it or send on its
  sessions; the one that polls it last has it.
  Like destroying a transport in C++, it must not race another thread's call on the same transport, `block()`
  excepted, which it is designed to end -- and `poll()` too, in Ruby and Python since #214 and in Java since #225:
  `close()` waits for an in-flight `block()` or `poll()` to return before freeing the transport -- in Ruby and
  Python for its timeout, then raising, in Java for as long as it takes -- so it never frees one under a running
  reactor pass or a callback it is delivering. A `start()` can now spend up to five seconds finishing a `poll()`-path
  stop on the caller's thread, delivering callbacks -- an acceptor's since #222, an initiator's since #221 -- and
  `close()` waits for that too: Python
  registers `start()` as it does `block()` and `poll()`, Java counts every `start()` already, and Ruby's `start()`
  runs `block()` on a thread of its own, which `close()` joins. Its `stop()` cancels that start, so it frees a stopped
  transport. Its other calls, which in Ruby and Python run without the GIL or
  GVL, still race a concurrent `close()`, as a C++ caller would race a `delete`, so end a poll loop -- stop it and poll to false --
  before closing from another thread, or close from its own thread. `close()` refuses a call made from inside an engine callback,
  in all three bindings (Java's since #230), which would delete the transport under the callback's own stack -- in Python and
  Java a `toApp` reached through `Session.sendToTarget`, on the caller's own thread, confirmed under AddressSanitizer.

`FieldMap.groups()` and `cloneInto()`, `GroupArena`, `DataDictionary.getOrderedFields` and its header,
trailer and message forms, and `sessionToPort()` are not wrapped: they returned engine internals and opaque
types nothing in a binding could use. Nor is `addGroupPtr`, which hands the message its argument to own and
free, so the group's proxy, or the message the group was a view into, freed it a second time (#198). `addGroup`
copies its argument instead. A session's `getDataDictionaryProvider()` and `getLogonTime()` are not wrapped, nor in
Python and Ruby are its `getStore()`, `getLog()` and `getAllowedRemoteAddresses()`: each returned an opaque handle
into the transport (#197).

An object with no C++ object behind it raises wherever it is used, as the receiver or as an argument. In Java that
is an object that was `delete()`d. Java passed its null pointer on: a method ran on it and crashed the JVM, and a
pointer argument read it as none, so `setString` parsed without the dictionary it was given. It now throws
`NullPointerException`. For the same case Python raises `ReferenceError` and Ruby SWIG's `ObjectPreviouslyDeleted`.
`null`, `None` and `nil` still mean none.

## Testing

```bash
# All three run from test/, through the ut, at and pt links the build creates there.
cd test

# Unit tests (Catch2)
./ut --quickfix-config-file cfg/ut.cfg --quickfix-spec-path ../spec

# Acceptance tests (Ruby): regenerates cfg/at.cfg, starts at and runs every definition.
# runat.sh begins with `killall ut at`, so don't run it beside another ut or at.
./runat.sh <port>

# Performance tests (pooled vs unpooled benchmarks included)
./pt -p <port> -c <count>
```

### Message pooling

For latency-critical applications, reuse `Message` objects instead of creating new ones per FIX string. `setString()` clears the message first, and clearing keeps the field vectors' capacity, so a reused message reallocates less. Repeating groups are still built afresh on every parse (#52):

```cpp
FIX::Message pooledMsg;
while (auto raw = receiveFromSocket()) {
  pooledMsg.setString(raw, false, &dataDictionary);
  processMessage(pooledMsg);
  // the next setString() clears pooledMsg; its field storage is kept for reuse
}
```

### Low-latency configuration

The engine's per-message costs were audited in #149. Several are settings or call patterns an
application can avoid today, without changing the engine:

- **Send through a cached `Session*`.** `Session::sendToTarget` rebuilds a `SessionID` from the
  message header and looks it up in the session registry, under a lock every sending thread
  shares, on every call (#164). Look the session up once and call `Session::send`, which fills in
  BeginString, SenderCompID and TargetCompID itself. Any thread may call it. The pointer stays
  valid until the `Acceptor` or `Initiator` that owns the session is destroyed: `stop()` does not
  delete sessions, the destructor does.

  ```cpp
  FIX::Session *session = FIX::Session::lookupSession(sessionID); // once, after start()
  // ...
  session->send(order);                                          // per message
  ```

- **No log on the hot path, or a buffered one.** `FileLog` formats a timestamp and writes each
  message line at once, and the outbound line is written under the session's lock just before the
  send. `FileLogFlush=N` buffers message lines instead (#153): about one write per 30 messages
  rather than one each, at the price of losing the last lines in a crash. `ScreenLog` flushes once
  per message. With no `LogFactory`, a session skips logging without taking its state lock.
- **Choose the store deliberately.** `FileStore` makes four syscalls for each message sent and one
  for each received (#151); `MemoryStoreFactory` makes none, and `NullStoreFactory` keeps nothing.
  `FileStoreSync=Y` adds an `fdatasync` per file written, and an `fsync` of the store's folder at a
  start and a reset, so stored data survives a host crash, at the device's write latency per message
  (#152, #313). `PersistMessages=N` keeps FileStore but stops it storing message bodies. Its
  sequence-number write per message remains. What is not stored cannot be resent, so a resend
  request is answered with a gap fill.
- **`SocketNodelay`** is on by default since #150. With it off, Nagle's algorithm can hold a small
  message for the peer's delayed ACK, up to ~40 ms on Linux.
- **Compare the transports on your hardware.** The threaded ones (`ThreadedSocketAcceptor`,
  `ThreadedSocketInitiator`) give each connection its own thread and, unless `SocketQueuedWrites=Y`,
  send synchronously. Since #156 the reactor ones send straight from the caller's buffer without a
  `poll()` first, which made `pt`'s reactor streaming benchmark about 28% faster; which is faster now
  depends on the machine.
- **Spin the threaded transports' reads.** `SocketBusyPoll=Y` makes a connection's thread spin on
  non-blocking reads instead of sleeping in `poll()`, removing the wakeup each message otherwise pays
  (#175): on this machine `pt`-style one-in-flight round trips on the threaded transport
  went from 30–36 μs to 19–22 μs at the median, and from 70–75 μs to 45–47 μs at p99. It takes a full core per connection, from accept() on, so pin it to cores nothing
  else uses; on a machine short of cores it is far worse than `N`.
  On this machine the kernel's own loopback round trip is about 10 μs even spinning, because a
  system call costs 0.9 μs under its CPU mitigations, so what is left of the engine's round trip is
  mostly the engine's own work and the kernel's.
- **Pin the connection threads.** With the threaded transports, `SocketThreadAffinity=<cpu list>`
  pins each session's connection thread to the CPUs given (#165). Pin the rest of the process with
  `taskset` or a cpuset. Pinning alone leaves the scheduler wakeup each inbound message pays, which on
  a busy machine dominates the tail; `SocketBusyPoll=Y` (above) replaces it with a spin, and needs the
  pinning.
- **Queue the threaded transports' writes when several threads send on one session.** By default the
  sending thread writes to the socket itself under the session's lock, so concurrent senders wait on
  each other's writes. `SocketQueuedWrites=Y` hands the write to the connection's own thread (#166).
  With four threads on one session, paced at 100 μs each, `send()` p50 fell from 16 to 5.5 μs and
  p99.9 from 68 to 23–29 μs. That pacing waited for each `send()` to return, so a stalled sender only
  delayed its next message. Open loop, as `ptsenders` measures, with the receiver spinning, the same
  case reads 12.5 to 3.7 μs and 149 to 24 μs, and delivery's median rises from 19 to 27 μs. Flat out,
  p99.9 fell from ~10 ms to 0.65–1.4 ms and delivery rose from
  10.6 to 4.7–7.3 μs a message, but p99 rose from 29 to 150–300 μs: past 4 MiB queued, a sender
  writes the queue itself. It costs every message a thread wake-up, which a single sender with one
  message in flight pays in full: `pt`'s threaded round trip goes from 33 to 52 μs, p99 from ~60 to
  ~127 μs. Other transports refuse it.
- **Do both when you can spare the core.** With `SocketQueuedWrites=Y` and `SocketBusyPoll=Y` together
  the spinning thread finds what is queued on its next turn, so the wake-up goes (#177). Senders still
  number and store each message under the session's lock, and still get `send()`'s result. Measured
  open loop, as `ptsenders` does, with the receiver spinning: with two threads on one session, 10,000
  to 80,000 messages a second in all, delivery's median was 14–15 μs, against
  22–25 μs with `SocketQueuedWrites=Y` alone, and against 13 μs up to 40,000 a second and 41 μs at
  80,000 with neither. `send()` p50 was 1.3–3.2 μs against 7.3–9 μs with neither, moving between the
  two from run to run; with each thread on its own physical core it stayed at 1.2–1.9 μs. Flat out it
  adds nothing to `SocketQueuedWrites=Y`, since the queue is rarely empty and the wake rarely paid:
  with four threads, over 22 runs each, the two took 4.5–9.5 and 5.3–9.3 μs a message, and neither
  setting 10.1–11.3 over 16. With more busy threads than cores the tail goes: four
  threads spinning between sends, at 40,000 a second in all, on this machine's four cores had an end to
  end p99 of 477 μs, against 2.9 ms with queued writes alone and 106 μs with neither. For one order in
  flight it is the wrong choice: against `SocketBusyPoll=Y` alone, a round trip's median rose by
  1.1–1.8 μs and its CPU by 17%.

#### The profile together

For one order in flight on the threaded transports, the settings above combine like this (#175):

```ini
[DEFAULT]
# Spin each connection thread's reads instead of sleeping in poll(). It takes a core per
# connection from accept() on, and must be the same for every session on an acceptor port.
SocketBusyPoll=Y
# The default since #150; the profile depends on it.
SocketNodelay=Y
# Store no message bodies: a resend request is answered with a gap fill.
PersistMessages=N

[SESSION]
# ... BeginString, SenderCompID, TargetCompID and the rest ...
# A core of its own for this session's spinning thread, which nothing else uses. Not in
# [DEFAULT]: there, every session's thread would be pinned to the same CPUs.
SocketThreadAffinity=2
```

In code: `MemoryStoreFactory` or `NullStoreFactory`, no `LogFactory`, and sends through a cached
`Session*`. Pin the rest of the process with `taskset` away from the connection threads' cores; a
thread that spins waiting for the reply needs a core too.

`pt` measures it as "Round trip NewOrderSingle, one in flight, on ThreadedSocket, busy-polled": the
benchmark baseline's threaded round trip with `SocketBusyPoll=Y` added. Like that row it uses
`MemoryStoreFactory`, no log, no data dictionary and `PersistMessages=N`, and its sending thread spins
for the echo. It is pinned by `taskset` rather than `SocketThreadAffinity`, since a benchmark cannot
know which CPUs a machine has. It spins three threads, so it skips itself where the process may use
fewer than three CPUs (`ptgate` pins three), and like the other two it runs at most 20,000 round
trips, because on a machine short of cores a trip takes milliseconds. Quiet and pinned to CPUs 1–3
on the benchmark baseline's machine, three runs of `./pt -p <port> -c 100000 -r 9` measured
20.7–21.3 μs per round trip (p50 19.6–19.9 μs, p99 42–43 μs), against 34.3–35.2 μs (p99 about 60 μs)
for the blocking-read row beside it.

One sleep remains. While another thread's `send()` holds a connection's socket, the connection
thread's spinning read waits in the kernel for the socket's lock, so with one order in flight, as in
`pt`'s row, the initiator's connection thread sleeps once per round trip. It is running again before
the reply arrives: timed in two runs of 300,000 round trips, the reply waited for it in 53 and 12 of
them, at most 0.13 and 0.01 μs a round trip on average (#175).

### Sanitizer verification

These recipes are how changes are checked under ThreadSanitizer and AddressSanitizer + UBSan. Run
them for anything touching locking, object lifetime, or the repeating-group arena.

CI runs them too (#92): the `sanitizers` job builds with the ASan + UBSan recipe below and with
TSan on the default allocator, both with the three database backends on (#358). For every change it
runs `ut`, the database cases against the runner's servers, and the acceptance
suite in both transports, which fails on a leak or a TSan report because `runat.sh` fails when `at`
exits non-zero. The concurrent-churn run below stays a local check.

**The ASan build must not enable the TBB allocator.** ASan detects heap errors through the allocator
it interposes. `tbb::scalable_allocator` suballocates from `libtbbmalloc`'s own slabs, which ASan
does not intercept, so blocks it returns carry no redzones and are invisible to LeakSanitizer. With
`-DENABLE_TBB_ALLOCATOR=ON` that covers `FieldMap::Fields` and the `SocketConnection` /
`SSLSocketConnection` send queues — every use of `ALLOCATOR` in `Utility.h`. Measured on this tree:
an identical 240-byte heap overflow and 4000-byte leak are both reported under the default allocator
and both pass silently under `tbb::scalable_allocator`. No flag changes this; it is inherent to an
uninstrumented allocator, so the TBB configuration simply has no ASan coverage of those two
containers. (Only `TBB::tbbmalloc` is linked, not `tbbmalloc_proxy`, so global `new`/`malloc` are
unaffected and everything else remains visible to ASan.)

#### Known baseline — the suite is clean

As of `74fe9320` (2026-09-25), when `ut` ran 56 test cases / 2034 assertions, it passed and
**exited 0 under every sanitizer** — ASan + UBSan with no leak record and no report, and
ThreadSanitizer with no warning — and it has stayed clean as it grew: 103 test cases on 2026-10-12,
which CI's sanitizer job runs for every change (#141). That is the baseline to diff against — anything a run reports is
yours. Re-verified at that commit rather than carried forward: `26aa506c` and `74fe9320` changed the
parse path, and `26aa506c` in particular added hand-written indexing over the message buffer on a
malformed-input path, which is exactly what ASan is for.

It took three changes to get there, all of one idiom. `FieldMap` stores fields by value in
`std::vector<FieldBase>`, so `addField` slices any derived field; reading the stored object back as
a `StringField`, `UInt64Field`, `IntField`, `MsgType` or `MsgSeqNum` is undefined behaviour, and
UBSan's `vptr` check saw every instance. The idiom is upstream and long-standing — the
`virtual ~FieldBase` that made it detectable dated to 2006 — and was not introduced by this fork.
It was inert **only** because no derived field type adds a data member or a virtual override, so
each access stayed inside the base object; one added member would have turned each into an
out-of-bounds read.

That destructor is gone as of `7782f9a9` — nothing ever owned a `FieldBase *`, so it bought nothing
and cost 8 bytes on every stored field — which also removes the `vptr` check as a detector. The
invariant it was detecting is asserted directly in its place: `FIX_ASSERT_FIELD_LAYOUT`, carried by
the `DEFINE_*_NUM` macros in `Field.h`, fails to compile if any of the 6,107 generated field classes
or the 11 hand-written intermediates ever stops being layout-identical to `FieldBase`. **If you add
a member to a field class, that assertion is what will stop you, and it is telling you the truth:
`FieldMap` would silently drop the member.**

| Cast | Removed by | Reports |
|---|---|---|
| Generated `FIXnn::Message::getHeader()`/`getTrailer()` casting `FIX::Header`/`FIX::Trailer` to the per-version subclass | the generator change; see `FieldMap`'s typed `set`/`get`/`isSet`/`getIfSet` | 17 |
| `FIELD_GET_REF` / `FIELD_GET_PTR` | `92877495` — now a `FieldRef<F>` and a `const FieldBase *` | 23 |
| `getField<T>()`'s `reinterpret_cast` | `2c065998` — now a `FieldRef<T>` | 25 |

All three read the value through `F::valueOf`, which takes a `FieldBase` and needs no cast.

The single leak record went with them: it was libstdc++'s `d_growable_string_callback_adapter`, the
buffer `__cxa_demangle` grows for each type name a UBSan report prints and never frees, so it
tracked the report count. It was 2,697,884 bytes in 173 records until `558f56d0`, `7383a9ef` and
`7bc5c74e` removed the orphaned test Sessions, the `poll()`-path `SocketServer` leak and the
`findCAList` leaks; 1,536 then 800 bytes while reports remained; zero once they did not.

The counts were identical with and without `ENABLE_TBB_ALLOCATOR` and in a static build, so they
were never an allocator or shared-library RTTI artefact.

**ThreadSanitizer is clean too, as of `f4c9c0c3`** — `ut` exited 0 with no warning, 56 test cases
and 2034 assertions then. That is the first result the TSan recipe has ever produced on this tree, and the
reason is worth recording rather than filing as an absence: `UtilityTestCase` joined a thread and
then detached the same id, which is undefined behaviour once `pthread_join` has invalidated the
handle. TSan does not report that — it aborts its own runtime on it, so `ut` exited 66 having run no
tests. Behind it, the two-argument `thread_spawn(func, var)` left its thread joinable while
discarding the id, which is a leak by construction. Two lines in the thread helpers were hiding the
entire thread-safety signal of a fork whose first stated divergence from upstream is thread safety.
The engine itself was correct on both counts; see the commit.

```bash
# TSan (thread safety)
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=thread" \
  -DHAVE_SSL=ON -DENABLE_TBB_ALLOCATOR=ON \
  -DQUICKFIX_LIB_OUTPUT_DIR=build-tsan/out
cmake --build build-tsan -j$(nproc)
build-tsan/out/ut --quickfix-config-file test/cfg/ut.cfg --quickfix-spec-path spec

# ASan + UBSan (memory errors)
# No -DENABLE_TBB_ALLOCATOR here: it would hide heap errors and leaks in
# FieldMap::Fields and the socket send queues (see above).
# -fno-sanitize-recover=undefined makes a UBSan finding fail the run: without it
# UBSan prints the runtime error and ut still exits 0, while the baseline above
# is "exits 0" (#65).
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DHAVE_SSL=ON \
  -DQUICKFIX_LIB_OUTPUT_DIR=build-asan/out
cmake --build build-asan -j$(nproc)
build-asan/out/ut --quickfix-config-file test/cfg/ut.cfg --quickfix-spec-path spec
```

To check the database stores and logs too, add `-DHAVE_MYSQL=ON -DHAVE_POSTGRESQL=ON -DHAVE_ODBC=ON`
to either recipe. Their cases need the servers that `CONTRIBUTING.md` sets up; the filter
`'*MySQL*,*PostgreSQL*,*Odbc*'` runs them alone. `src/C++/config.h` is tracked and records the
options, so restore it afterwards.

The acceptance suite runs under the ASan build too: point `test/at` at `build-asan/out/at` and run
`./runat.sh 54321` and `./runat.sh 54321 -t`. Until #84 that could not report a leak — `at` never
returned from `main`, and SIGTERM's default action skips LeakSanitizer's at-exit check. `at` now
stops its acceptor and returns on SIGTERM, and `runat.sh` fails when `at` exits non-zero, so a leak
report, a crash in `Acceptor::stop()` or a shutdown that takes more than 30 seconds fails the run.
As of #84 all 470 definitions pass under ASan + UBSan in both transports, and `at` exits 0 — no
leak — after each; a leak injected into the same binary is reported and fails it.

A sanitizer build of `at` is slow to start — about 30 seconds under ASan or TSan for the reactor,
two minutes for the threaded transport under TSan — so `runat.sh` waits up to 300 seconds for `at`
to listen before running any definition. Before #85 it did not wait, and `Runner.rb` gives each
definition only 29 seconds to connect, so the first one or two definitions of a TSan run failed with
`Connection refused`. As of #85 all 470 pass under TSan (default allocator) in both transports,
with no report and `at` exiting 0.

#### Exercising the concurrent paths

`ut` under TSan barely drives what is concurrent in production — the reactor's
`poll()` loop, the per-connection threads of the `Threaded*` transports, and the
session registry under `s_mutex`. Two runs cover those (this is issue #15):

- The acceptance suite against a TSan build of `at`, in both transports
  (`./runat.sh 54321` and `./runat.sh 54321 -t`, pointing `test/at` at the TSan
  binary). It drives one connection at a time.
- A concurrent-churn driver — many workers repeatedly connect, log on to the
  configured sessions and close (cleanly, with a reset, or mid-message) — which is
  what actually races connections against each other, the accept path and the
  registry. `test/churn.rb` is the driver and `test/runchurn.sh` runs `at` under it:
  `./runchurn.sh 54321 16 120` (16 workers for 120 seconds) or with `-t` after the
  seconds for the threaded transport, again with `test/at` pointing at the TSan
  binary. Like `runat.sh` it waits for `at` to listen and fails if `at` exits
  non-zero, which is how a sanitizer report surfaces; the driver itself fails only
  if `at` stops accepting connections. The driver behind the results below was never
  checked in; this one was written to the description above (#94).

As of this writing both are clean in both transports: the engine reported no data
race under either. The one race the churn driver found was in the acceptance
driver's own `MessageCracker` (a set shared across sessions), now guarded; the
engine was clean.

Re-run with the checked-in driver on 2026-10-10 (16 workers, 120 seconds, the 7
sessions of `cfg/at.cfg`): clean under TSan with the default allocator and under
ASan + UBSan, in both transports, with `at` exiting 0 every time — 143,000 to 167,000
connections per reactor run and 30,000 to 32,000 per threaded run. The threaded transport
completes fewer because `ThreadedSocketConnection::setSession` holds a connection
whose session is already logged on for up to 5 seconds, waiting for it to free up,
where the reactor refuses it at once; that is upstream's design, and the driver
gives up on a logon after one second so that it closes connections inside that
wait as well.

**Build the concurrent-path TSan run with the default allocator, not
`ENABLE_TBB_ALLOCATOR`.** `tbb::scalable_allocator` keeps its own per-thread
freelists, and TSan cannot see the synchronization in them, so under the threaded
transport — where one connection's freed message memory is handed to another
connection's thread — it reports races on recycled `FieldBase`/`std::string`
blocks that are not races. Measured on this tree: the churn driver produced 31
such reports under `ENABLE_TBB_ALLOCATOR=ON` and **zero** under the default
allocator, same code. (The `ut` TSan recipe above keeps `ENABLE_TBB_ALLOCATOR=ON`
because `ut` does not recycle memory across threads heavily enough to trip this,
and it stays clean; the heavily threaded run needs the default allocator to be
readable.) The run is slow — full acceptance twice under TSan — so it is a local
gate for transport and concurrency changes, not a per-push CI step.

## License

This fork is licensed under [AGPL-3.0](LICENSE). The original QuickFIX code remains under the QuickFIX Software License, Version 1.0, in [LICENSE-QuickFIX](LICENSE-QuickFIX) — upstream's file headers, which say that license appears "in the file LICENSE", refer to that text.

This product includes software developed by quickfixengine.org (http://www.quickfixengine.org/).

## Upstream

This is a fork of [quickfix/quickfix](https://github.com/quickfix/quickfix). It no longer merges from upstream; fixes from there are ported by hand when they are wanted. Send contributions here, fork-specific or not: a change submitted upstream does not reach this fork.

## Issues

Report bugs and request features on [GitHub Issues](https://github.com/dudleylane/quickfix/issues). Report security vulnerabilities privately instead, as [SECURITY.md](SECURITY.md) describes.
