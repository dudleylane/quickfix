require 'quickfix'
require 'quickfix_fields'
require 'quickfix40'
require 'quickfix41'
require 'quickfix42'
require 'quickfix43'
require 'quickfix44'

module Quickfix
	class DataDictionary
		def getFieldName( field )
			name = String.new
			if( _getFieldName(field, name) )
				return name
			else
				return nil
			end
		end

		def getValueName( field, value )
			name = String.new
			if( _getValueName(field, value, name) )
				return name
			else
				return nil
			end
		end

		def getFieldTag( field )
			tag = 0
			return  _getFieldTag(field, tag)
		end

		def getGroup( msgType, group )
			delim = 0
			dictionary = Quickfix::DataDictionary.new
			delim = _getGroup( msgType, group, delim, dictionary )
			return nil if delim == nil
			return [delim, dictionary]
		end
	end

	# Equal by value, as the engine compares (#193): ==, eql? and hash by the
	# session's string, so two SessionIDs naming one session are equal, as Hash
	# keys too. Written here rather than in the wrapper, whose == would raise
	# TypeError for an object of another type, which Array#include? or a Hash
	# lookup can hand it.
	class SessionID
		def ==( other )
			other.is_a?( SessionID ) && to_s == other.to_s
		end
		alias eql? ==

		def hash
			to_s.hash
		end
	end

	# Equal and in order by value, as the engine compares (#375). A time that is
	# used as a Hash key must not be changed.
	class DateTime
		include Comparable

		def <=>( other )
			[m_date, m_time] <=> [other.m_date, other.m_time] if other.is_a?( DateTime )
		end

		def eql?( other )
			other.is_a?( DateTime ) && self == other
		end

		def hash
			[m_date, m_time].hash
		end
	end

	# The thread start() runs block() on. It is the transport's @quickfixThread
	# before block() can run: one whose record raised never runs block(), and the
	# raise is start()'s. The outcome is handed to the thread from an ensure that
	# runs to its end (_uninterrupted), as KeepsArguments' does; the thread reads
	# one hand-off, so a second is never read. The thread is made inside the begin,
	# so an interrupt arriving once it may exist, even before Thread.new returns
	# it, cannot leave it waiting.
	def self._startThread(transport)
		gate = Thread::Queue.new
		recorded = false
		begin
			thread = Thread.new { transport.block if gate.pop }
			transport.instance_variable_set(:@quickfixThread, thread)
			recorded = true
		ensure
			_uninterrupted { gate.push(recorded) }
		end
		thread
	end

	# start runs block() on a new thread, which clears m_stop (marking the transport
	# started) only once it has entered block(). stop() does nothing while the
	# transport is still marked stopped, so a stop() right after start() would miss
	# it and leave block() running until exit (#206). Wait until block() has entered,
	# or its thread has ended because block() raised -- a failed start still surfaces
	# when the returned thread is joined (#123) -- or returned, because a stop() came
	# in while it finished a poll()-path stop (#222). m_stop is atomic, so isStopped
	# reads it without a race.
	# block() runs through rb_thread_call_without_gvl2, which skips the call when an
	# interrupt is already pending on the thread and so returns without running it. For
	# a Thread#kill or raise that is intended -- let it end the thread -- but for any
	# other pending interrupt it would leave the transport silently unstarted (#219),
	# so the wrapped block() returns false on such a skip. Retry here: the Ruby VM
	# delivers a pending kill or raise at this loop edge (ending the thread) and clears
	# a benign interrupt, so the next attempt runs. Re-dispatching block() re-checks the
	# receiver, so a transport deleted between attempts raises rather than running
	# through a freed pointer.
	# stop() shares that skip: the generic without-GVL wrapper would run a skipped stop() with the GVL
	# held, which on a threaded transport deadlocks the join against the "quickfix callbacks" threads
	# (#220). The wrapped stop() returns false on a skip too, so the same retry runs it GVL-released -- the
	# VM delivers a pending kill/raise (ending the thread) or clears a benign interrupt at the loop edge.
	# It passes stop()'s optional force argument through, and is defined on both transport base classes,
	# below RefusesStopOnSpawner#stop (which super-calls it) for the threaded transports.
	class Initiator
		def start
			thread = Quickfix._startThread(self)
			begin
				sleep 0.0001 while thread.alive? && isStopped
			rescue ::RuntimeError => error # not FIX's, which a bare name means in this module (#386)
				# A stop() made while block() finishes a poll()-path stop cancels the start (#222): block() returns with
				# the transport stopped, and a close() on another thread may delete it before this loop sees the thread
				# end. Then the wait is over; joining the thread reports how block() went. ObjectPreviouslyDeleted is
				# matched by name: SWIG defines the class only when it first raises one.
				raise unless error.class.name == 'ObjectPreviouslyDeleted' && thread.join(1)
			end
			thread
		end

		alias_method :__quickfix_block, :block
		def block
			nil while __quickfix_block == false
		end

		alias_method :__quickfix_stop, :stop
		def stop(*args)
			nil while __quickfix_stop(*args) == false
		end
	end

	class Acceptor
		def start
			thread = Quickfix._startThread(self)
			begin
				sleep 0.0001 while thread.alive? && isStopped
			rescue ::RuntimeError => error # not FIX's, which a bare name means in this module (#386)
				# A stop() made while block() finishes a poll()-path stop cancels the start (#222): block() returns with
				# the transport stopped, and a close() on another thread may delete it before this loop sees the thread
				# end. Then the wait is over; joining the thread reports how block() went. ObjectPreviouslyDeleted is
				# matched by name: SWIG defines the class only when it first raises one.
				raise unless error.class.name == 'ObjectPreviouslyDeleted' && thread.join(1)
			end
			thread
		end

		alias_method :__quickfix_block, :block
		def block
			nil while __quickfix_block == false
		end

		alias_method :__quickfix_stop, :stop
		def stop(*args)
			nil while __quickfix_stop(*args) == false
		end
	end

	# What a transport hands out of itself -- a Session from lookupSession,
	# registerSession or getSession, and the transport's log -- dies with it
	# (#197; quickfix.i). Each such view keeps its transport, as @quickfixOwner,
	# so the GC, which frees a transport with no Ruby code running, never frees
	# one a view can reach. And each is kept here, under a number of its own
	# (Quickfix._viewNumber), so that _destroyTransport ends the views of what a
	# transport's destructor frees, and a constructor that raised those of the
	# sessions it had made: from then on they raise ObjectPreviouslyDeleted. But a
	# lookup's C++ call runs without the GVL, and the GC can run in any Ruby call,
	# so between the lookup's find and its view's keep the transport can be deleted
	# or collected, or its constructor can end. Those ends then miss the view, and
	# it once stayed live over a freed session (GHSA-pj86-5g8j-376h): keep and found
	# refuse such a view, and the lookup returns nil. A view's address is what it
	# points at until it is ended. The maps are weak, so a view the GC collects
	# leaves them, and an owner too; their keys, numbers and addresses, are never
	# collected. Nothing deletes from them but the GC. Which sessions are made, how
	# many times sessions were freed, and what the deletes being made will free, are
	# kept in C++ (QuickfixOwned in quickfix.i), where the GC's free function can
	# change them as it frees a transport. The rest runs here rather than in C++,
	# where a raise or a kill landing in a call into Ruby would skip C++
	# destructors.
	module TransportViews
		SESSIONS = ObjectSpace::WeakMap.new # a number => a session's view
		LOGS = ObjectSpace::WeakMap.new # a number => a transport's log's view
		OWNERS = ObjectSpace::WeakMap.new # a session's address => its transport
		# Session.lookupSession as SWIG defines it, before the prepend below.
		LOOKUP = Session.singleton_class.instance_method(:lookupSession)

		# A view of a session (into SESSIONS) or a log (LOGS), owned by owner, or by
		# the session's transport if none is given. A proxy that owns its object,
		# such as a script's own Log, is not a view. With no owner given, the view
		# of a session made (Quickfix._made) whose transport OWNERS then does not
		# have is ended, and nil returned: the GC has found the transport unreachable
		# and will free it, view or no view. So is the view of a session neither made
		# nor owned while a transport's constructor runs (KeepsArguments), since that
		# constructor may yet raise and free it, unless onCreate was told of it on this
		# thread, by a constructor running here (Quickfix._constructingElsewhere):
		# onCreate runs on the thread that called the constructor, before its transport
		# has its sessions. A constructor whose application is not the script's -- a
		# NullApplication, or a SynchronizedApplication of one -- tells no thread of its
		# sessions, so a log that looks one up meanwhile gets nil, on its own thread
		# too. So is the view of what a delete being made will free (Quickfix._dying),
		# which may have ended the views it knew of already, unless this thread is
		# making every such delete (Quickfix._dyingElsewhere): the delete's own
		# callbacks run on it. No transport is deleted while its constructor runs
		# (_destroyTransport), so what a delete frees is made and owned, unless the
		# constructor's ensure raised before it made them. In this order: the view is
		# kept first; whether its session is made is read before OWNERS, as constructed
		# writes OWNERS, then Quickfix._made, then walks SESSIONS; whether it will be
		# freed after the view is kept, as _destroyTransport marks it, then ends the
		# views; and whether a constructor elsewhere may be making it after made and
		# OWNERS, as KeepsArguments counts a constructor out only once its sessions are
		# made, or freed and the free counted.
		def self.keep(view, owner, views)
			address = view && Quickfix._viewAddress(view)
			return view unless address
			views[Quickfix._viewNumber] = view
			made = owner.nil? && Quickfix._madeSession(address)
			owner ||= OWNERS[address]
			# _dyingElsewhere only of a session marked at all: a lookup's common path makes one call.
			dying = Quickfix._dyingAt(address)
			dying = Quickfix._dyingElsewhere(address) if dying > 0
			if dying > 0 || (!owner && (made || Quickfix._constructingElsewhere(address)))
				Quickfix._endView(view)
				return nil
			end
			view.instance_variable_set(:@quickfixOwner, owner) if owner
			view
		end

		# The view of a session that Session.lookupSession or registerSession found
		# (the block's), kept, and checked if sessions were freed meanwhile
		# (Quickfix._frees): unless Session.lookupSession(*lookup) then finds the
		# same session, the view is ended and nil returned. A delete or a collection
		# that ends between the find and the keep takes the session's owner and marks
		# with it, so nothing keep asks shows that the session is gone.
		def self.found(lookup)
			frees = Quickfix._frees
			view = keep(yield, nil, SESSIONS)
			address = frees != Quickfix._frees && view && Quickfix._viewAddress(view)
			return view unless address
			now = LOOKUP.bind_call(Session, *lookup)
			return view if now && Quickfix._viewAddress(now) == address
			Quickfix._endView(view)
			nil
		end

		# Sessions were freed, by a delete or by a constructor that raised: called
		# after they were, before their views are ended. The GC's free function
		# counts its own (QuickfixOwned in quickfix.i).
		def self.sessionsFreed
			Quickfix._sessionsFreed
		end

		def self.endAt(addresses)
			doomed = addresses.to_h { |address| [address, true] }
			[SESSIONS, LOGS].each do |views|
				views.each_value { |view| Quickfix._endView(view) if doomed[Quickfix._viewAddress(view)] }
			end
		end

		# A constructor that raised freed the sessions it had made, and onCreate
		# can have handed out a view of one.
		def self.endDangling
			live = Quickfix._liveSessions.to_h { |address| [address, true] }
			SESSIONS.each_value do |view|
				address = Quickfix._viewAddress(view)
				Quickfix._endView(view) if address && !live[address]
			end
		end

		# A transport made: its sessions' views keep it from now on, and so do the
		# ones onCreate handed out before it existed. Its sessions are made
		# (Quickfix._made) once OWNERS has them. A view whose owner cannot be set
		# cannot hold the transport, and is ended; the write itself is the test.
		def self.constructed(transport, sessions)
			mine = sessions.to_h { |address| [address, true] }
			sessions.each { |address| OWNERS[address] = transport }
			Quickfix._made(sessions)
			SESSIONS.each_value do |view|
				next unless mine[Quickfix._viewAddress(view)] && !view.instance_variable_get(:@quickfixOwner)
				begin
					view.instance_variable_set(:@quickfixOwner, transport)
				rescue FrozenError
					Quickfix._endView(view)
				end
			end
		end
	end

	# An initiator or acceptor holds C++ references to the application, store
	# factory, settings and log factory it was made with, so they must live as
	# long as it does: keep them on the Ruby object, from before super, whichever
	# class made it (#107). Kept there, they still went in the same GC as the
	# transport, in any order, and its destructor used its store and log
	# factories (#201): those are pinned from C++ too, until its C++ object is
	# deleted. And its views (TransportViews): in ensure, so that a kill landing
	# once the transport exists still gives them their owner. A transport that
	# exists has a session; one whose constructor raised has none. The
	# constructor counts as running (Quickfix._constructionStarted), and the
	# transport as constructing (CONSTRUCTING), from before super until the
	# ensure has done that, or has raised trying (Quickfix._constructionEnded).
	# _destroyTransport refuses a transport still constructing: from its C++
	# constructor's return another thread can reach it, through ObjectSpace as
	# the exit hook does, and the mask defers interrupts, not other threads. The
	# ensure runs its work to its end (Quickfix._uninterrupted), as
	# _destroyTransport's does, so an interrupt arriving meanwhile waits for it:
	# cut short, it left the views onCreate took live over the sessions a failed
	# constructor freed, or those of a transport made with nothing to hold it.
	# super keeps the caller's mask. Once super has begun, nothing is written to the
	# transport but start()'s record of its thread, whose refusal refuses the start
	# (Quickfix._startThread): what the binding keeps of it from then on is in C++
	# or in this file's module tables. A script can freeze a transport at any time,
	# even from onCreate, and a write that raised FrozenError cut short the
	# bookkeeping after it.
	module KeepsArguments
		# The transports whose constructors are running, by identity, so that what
		# a transport says of itself plays no part.
		CONSTRUCTING = {}.compare_by_identity

		def initialize(*args)
			@quickfixCloseMutex = Thread::Mutex.new # serialises #close (#207)
			@quickfixArguments = args
			told = [nil] # what Quickfix._constructionStarted fills and _constructionEnded empties
			Quickfix._uninterrupted do
				CONSTRUCTING[self] = true
				Quickfix._constructionStarted(told)
			end
			super
		ensure
			begin
				Quickfix._uninterrupted do
					sessions = Quickfix._sessionAddresses(self)
					if sessions.empty?
						TransportViews.sessionsFreed
						TransportViews.endDangling
					else
						Quickfix.send(is_a?(Initiator) ? :_quickfixPinInitiator : :_quickfixPinAcceptor, self, args[1], args[3])
						TransportViews.constructed(self, sessions)
					end
				end
			ensure
				Quickfix._uninterrupted do
					CONSTRUCTING.delete(self)
					Quickfix._constructionEnded(told) if told
				end
			end
		end
	end

	constants.map { |name| const_get(name) }.each do |klass|
		next unless klass.is_a?(Class) && (klass < Initiator || klass < Acceptor)
		klass.prepend(KeepsArguments)
	end

	# SynchronizedApplication holds a C++ reference to the application it wraps but
	# kept nothing referring to the script's object, so once the script dropped its
	# own reference the GC freed the application and the next callback through the
	# wrapper used freed memory (#208). Keep it on the wrapper's own object, the way
	# KeepsArguments keeps a transport's arguments: before super, so a wrapper whose
	# keep raises -- one a subclass froze before super -- has no C++ object to call
	# through (#275).
	module KeepsApplication
		def initialize(application, *args)
			@quickfixApplication = application
			super
		end
	end
	SynchronizedApplication.prepend(KeepsApplication)

	module TransportGetters
		def getSession(*args)
			TransportViews.keep(super, self, TransportViews::SESSIONS)
		end

		def getLog(*args)
			TransportViews.keep(super, self, TransportViews::LOGS)
		end

		# The store factory it was made with, which KeepsArguments keeps: SWIG
		# returned a second proxy of it, which owned nothing and kept nothing alive
		# (#197). getApplication returns the script's own object already (quickfix.i).
		def getMessageStoreFactory
			@quickfixArguments[1]
		end
	end
	[Initiator, Acceptor].each { |klass| klass.prepend(TransportGetters) }

	class << Session
		prepend(Module.new do
			def lookupSession(*args)
				TransportViews.found(args) { super }
			end

			# Only a session lookupSession hands out is registered: C++ would keep the
			# registration of one whose view is refused, and an unregister goes by
			# SessionID, which can name another session by then. Anything but a
			# SessionID goes to C++ unchecked, which raises as before.
			def registerSession(*args)
				TransportViews.found(args) { super } if !args.first.is_a?(Quickfix::SessionID) || lookupSession(*args)
			end
		end)
	end

	# Deletes transport, as at exit, unless its constructor (KeepsArguments) or its
	# block() or poll() is still running: false then. The views of what its
	# destructor frees are ended before it runs, and again after, since a Ruby store
	# or log factory runs inside it (#197). From before the first end until this
	# returns, what it will free is marked (Quickfix._dying), for this thread too,
	# whose views of it alone are kept meanwhile (TransportViews.keep): one that
	# another thread's lookup kept after the first end would be live over a freed
	# session once the delete ran.
	#
	# The delete runs without the GVL (#267), so another thread's Thread#raise or
	# Thread#kill can arrive while it runs, and Ruby delivers it as _destroyAcceptor
	# returns, before destroyed is set. So the second end is in an ensure, which
	# runs to its end (_uninterrupted) and asks whether this call's delete
	# was made: the transport has given its pointer up (Quickfix._released), and
	# this thread has made a delete since the call began (Quickfix._deletesMade,
	# which a delete counts before it returns). Both are asked of C++, since a script
	# may have frozen the transport or the thread, which then cannot be written to.
	# Another thread's delete of it changes only the first; a delete of another
	# transport that a trap handler or a finalizer makes on this thread meanwhile,
	# only the second. Only a transport deleted lets its sessions' owners go; one
	# whose delete was refused lives on. The marks are ended however this returns. A
	# deleted transport is closed: a second close() returns. The delete itself is
	# not masked: its callbacks keep the caller's mask, as under poll(), so one that
	# never returns can still be killed, at exit too.
	def self._destroyTransport(transport)
		initiator = transport.is_a?(Initiator)
		return false if KeepsArguments::CONSTRUCTING.key?(transport)
		return false if Quickfix.send(initiator ? :_initiatorBlocking : :_acceptorBlocking, transport)
		addresses = Quickfix._transportAddresses(transport)
		sessions = Quickfix._sessionAddresses(transport)
		deletes = Quickfix._deletesMade
		dying = [nil] # what Quickfix._dying fills and _dyingOver empties
		destroyed = nil
		begin
			_uninterrupted { Quickfix._dying(addresses, dying) }
			TransportViews.endAt(addresses)
			destroyed = Quickfix.send(initiator ? :_destroyInitiator : :_destroyAcceptor, transport)
		ensure
			begin
				_uninterrupted do
					if Quickfix._deletesMade != deletes && Quickfix._released(transport)
						TransportViews.sessionsFreed
						TransportViews.endAt(addresses)
						sessions.each do |address|
							TransportViews::OWNERS[address] = nil if TransportViews::OWNERS[address].equal?(transport)
						end
					end
				end
			ensure
				_uninterrupted { Quickfix._dyingOver(addresses, dying) }
			end
		end
		destroyed
	end

	# Every interrupt deferred, Thread#kill's included (#267).
	UNINTERRUPTED = { Object => :never }.freeze

	# Runs the block with every interrupt deferred (UNINTERRUPTED), and to its
	# end: again from its start each time it raises, and then raises the first
	# exception it raised (Quickfix._toItsEnd). No mask defers a trap proc, which
	# Ruby runs on the main thread as any C method returns: one that raised or
	# exited there left the block half done, and views live over freed sessions
	# (GHSA-pj86-5g8j-376h). So each block given here can be run again from its
	# start: what it starts or ends, it starts or ends once (the cells
	# Quickfix._dying, _dyingOver, _constructionStarted and _constructionEnded
	# take), and the rest it can do again: a second _sessionsFreed only makes
	# TransportViews.found look again.
	def self._uninterrupted(&block)
		Thread.handle_interrupt(UNINTERRUPTED) { Quickfix._toItsEnd(&block) }
	end

	# Stops transport, waits up to timeout seconds for the thread #start made and for block() to
	# finish, then deletes it (_destroyTransport: unregisters its sessions, lets its factories go
	# (#201), ends its views (#197)). Shared by #close and the at_exit hook. Returns :destroyed; or
	# :running if it was still blocking at the deadline or _destroyTransport refused the delete, so it
	# was not deleted; or the Exception that joining the thread raised if start had failed (#123) --
	# after the delete, so a caller can report it. Does not raise; #close turns these into its contract.
	def self._closeTransport(transport, timeout = 15)
		transport.stop
		thread = transport.instance_variable_get(:@quickfixThread)
		failure = nil
		begin
			thread.join(timeout) if thread
		rescue ::Exception => error
			# Ruby's: in this module a bare Exception is FIX's, and one of any other class, raised into #start's thread by
			# the script for instance, left here before the delete (#386). While that thread lives, what is raised here is
			# this thread's own, an Interrupt or a Timeout's, and goes on at once.
			raise if thread.alive?
			failure = error
		end
		blocking = transport.is_a?(Initiator) ? :_initiatorBlocking : :_acceptorBlocking
		deadline = Time.now + timeout
		sleep 0.05 while Quickfix.send(blocking, transport) && Time.now < deadline
		return :running if Quickfix.send(blocking, transport)
		# _destroyTransport refuses (returns false) if the transport is constructing or blocking again, or
		# if its pointer is already gone, so it was not deleted here: report :running, so that #close
		# raises rather than return as though it had closed a live transport.
		return :running unless Quickfix._destroyTransport(transport)
		failure || :destroyed
	end

	# The threaded transports' callbacks run on Ruby threads of the binding's while
	# the engine thread that made each waits (#104), and stop joins the
	# transport's threads. A call a callback makes runs on the thread waiting for
	# it (#266), and stop leaves that thread for later if it is one of the
	# transport's, as in C++ and Python, but joins the rest, whose callbacks run on
	# Ruby threads of their own. So a callback may stop a transport (#269), its own
	# included. When no thread can be made for an engine thread's callbacks, the
	# binding's "quickfix spawner" runs the callback itself, and the engine
	# threads waiting for it to make theirs wait for that callback too: a stop
	# there would wait for them, and they for it, as when one Ruby thread ran every
	# connection's callbacks (#111). There stop raises.
	module RefusesStopOnSpawner
		def stop(*args)
			if Quickfix._onSpawnerThread
				raise ThreadError, "#{self.class}#stop cannot be called from a callback the binding runs without a " \
					"thread of its own, as when no thread could be made for it. Stop it from another thread."
			end
			super
		end
	end

	[ThreadedSocketInitiatorBase, ThreadedSocketAcceptorBase,
	 ThreadedSSLSocketInitiatorBase, ThreadedSSLSocketAcceptorBase].each { |klass| klass.prepend(RefusesStopOnSpawner) }

	# A script that keeps a transport reachable from its factory or application -- the #201 pin keeps the
	# transport while such a reference stands -- can end it deterministically with #close, rather than wait
	# for the GC or the at_exit hook (#207). close stops the transport, waits for the thread #start made and
	# for block() to finish, then deletes it: its sessions are unregistered, its factories let go, its views
	# ended. It raises if called from inside an engine callback -- it would delete the transport under the
	# callback's own stack -- and if the transport is still
	# running after timeout seconds. close is the delete. It waits for an in-flight block() or poll() to return
	# before freeing the transport, so it never frees one under a running reactor pass, or under a callback one
	# is delivering (#214). As when a transport is destroyed in C++, it must still not race the transport's other
	# calls on another thread; the graceful path for a poll loop is to stop it and poll to false before closing
	# from another thread, or to close from the poll thread itself. Idempotent; afterward the proxy raises ObjectPreviouslyDeleted, as a deleted view
	# does (#197). In a process forked from the program that runs the transport it does nothing, and neither does
	# stop: the two share the transport's connections (#337; Quickfix._released).
	module Closeable
		def close(timeout = 15)
			# Refuse from inside any callback, and before taking the lock. Quickfix._inCallback counts the
			# engine callbacks running on this thread (the binding bumps it around every one), so this
			# catches close() reached through onLogon, fromApp, a toApp sent via Session.sendToTarget, or a
			# poll() the script drives -- each of which would delete the transport under the callback's own
			# stack, a use-after-free. Checking before the mutex also means a callback that reaches close()
			# while another thread holds it raises rather than blocking on it, which on a threaded transport
			# is the connection thread this callback's stop() would then wait for (#111). owned? refuses a
			# reentrant close() on the thread already in one -- the non-reentrant mutex would deadlock it -- and one
			# on the main thread once the at_exit hook has kept the mutex of a transport it left stopping (#240).
			if Quickfix._inCallback
				raise ThreadError, "#{self.class}#close cannot be called from inside an engine callback: it " \
					"would delete the transport under the callback's own stack. Close it from another thread."
			end
			if @quickfixCloseMutex.owned?
				raise ThreadError, "#{self.class}#close cannot be called on a thread already closing it: on the " \
					"main thread, once the at_exit hook has left it stopping, the binding deletes it after Ruby " \
					"ends its threads."
			end
			@quickfixCloseMutex.synchronize do
				return if Quickfix._released(self)
				result = Quickfix._closeTransport(self, timeout)
				raise "#{self.class}#close: the transport is still running after #{timeout} s" if result == :running
				raise result if result.is_a?(::Exception) # start had failed (#123); deleted first, reported now
			end
			nil
		end
	end
	[Initiator, Acceptor].each { |klass| klass.prepend(Closeable) }

	# At exit Ruby frees every object in no particular order, and an initiator or
	# acceptor freed after its store factory, log factory or application used them
	# from its destructor, which crashed the process (#105). at_exit runs before
	# that, while they are all alive: close each one not already closed, through the
	# same _closeTransport #close uses -- but swallowing a failed start's error
	# (#123), which #close reports and a script can override, and which must not stop
	# the exit hook from closing the rest. One deleted has given its pointer up
	# (Quickfix._released), so a later pass leaves it alone, as a second #close
	# returns, and so does a forked process each transport of the program it was
	# forked from (#337).
	#
	# The hook cannot close a transport whose callback is still running -- one that
	# will not return, under block() or poll(), or on a threaded transport's
	# connection thread: it can only wait, and then leave it. A threaded transport's
	# stop() waits for the callbacks its connection threads run, so the hook runs
	# each stop() on a thread of its own and waits for it no longer than for the
	# rest (#240): run on the hook's thread, the stop() of a transport whose
	# callback never returned held the hook for ever, and Ruby never got past it.
	# After the at_exit hooks Ruby kills its other threads, which ends such a
	# callback and the block() or poll() under it (#147), or lets the stop() waiting
	# for it return, and then frees everything; but in between it runs every
	# finalizer proc, while every object is still alive. The proc on EXIT_PASS runs
	# the pass again there, and deletes in order what the hook left, and any
	# transport made after the hook ran (#224). One whose callback is stopping it
	# waits for that stop(), and then for the thread it left (#269).
	#
	# Each pass closes a transport holding its close mutex, as #close does, so the
	# two never close one transport at once (#276): a transport whose #close is
	# running on another thread, the hook leaves to that #close, and to the proc,
	# which runs once Ruby has ended that thread, releasing the mutex. Without it,
	# the hook's stop() returned with that #close's, and one of the two deleted the
	# transport while the other's stop() was still reading it, or found it gone and
	# reported it still running. For the same reason the hook keeps the mutex of a
	# transport it leaves with its stop() still running (#240): a #close on the
	# main thread then raises, and one on another thread waits until Ruby ends it.
	# The proc takes the mutex when it can, and closes the transport without it
	# when it cannot: no thread is left to hold it then, only a fiber that will
	# never resume, or the hook that kept it, and a transport left there would be
	# freed after its factories.
	@exitTimeout = 15

	# How long each exit pass waits for a transport: _closeTransport's timeout, in
	# seconds. A test seam; the tests shorten it.
	def self._exitTimeout=(seconds)
		@exitTimeout = seconds
	end

	# leave: transports this pass leaves alone; a test seam. last: the proc's pass,
	# after Ruby has ended its other threads.
	def self._closeAtExit(leave = [], last = false)
		[Initiator, Acceptor].each do |kind|
			ObjectSpace.each_object(kind).to_a.each do |transport|
				begin
					next if Quickfix._released(transport) || leave.any? { |each| each.equal?(transport) }
					# KeepsArguments makes the mutex before anything else, so one without it has no #close running.
					mutex = transport.instance_variable_get(:@quickfixCloseMutex)
					locked = mutex&.try_lock
					next if mutex && !locked && !last
					begin
						next if Quickfix._released(transport)
						# A stop() past the deadline still runs on its thread, and reads the transport once the
						# engine's stop() returns: the pass keeps the mutex, so no #close deletes the transport
						# under it (#276), and leaves it to the proc's pass.
						if !last && !Quickfix._stoppedWithin(transport, @exitTimeout)
							locked = false
							next
						end
						Quickfix._closeTransport(transport, @exitTimeout)
					ensure
						mutex.unlock if locked
					end
				rescue StandardError
				end
			end
		end
	end

	# Whether transport's stop(), run on a thread of its own, returned within timeout seconds; what it raised is
	# raised here. The hook's pass leaves a transport whose stop() has not returned to the proc's, which Ruby runs once
	# it has ended the callback holding the stop() up (#240). The proc's pass stops on its own thread: no callback
	# runs by then.
	def self._stoppedWithin(transport, timeout)
		stopper = Thread.new do
			Thread.current.report_on_exception = false
			transport.stop
		end
		stopper.name = 'quickfix exit stop'
		!stopper.join(timeout).nil?
	end

	at_exit { _closeAtExit }
	EXIT_PASS = Object.new
	ObjectSpace.define_finalizer(EXIT_PASS, proc { _closeAtExit([], true) })

	# The plain names Python has for these too (#139). Every transport keeps its
	# arguments through KeepsArguments above, so they add nothing else.
	class ThreadedSocketInitiator < ThreadedSocketInitiatorBase; end
	class ThreadedSocketAcceptor < ThreadedSocketAcceptorBase; end
	class SSLSocketInitiator < SSLSocketInitiatorBase; end
	class SSLSocketAcceptor < SSLSocketAcceptorBase; end
	class ThreadedSSLSocketInitiator < ThreadedSSLSocketInitiatorBase; end
	class ThreadedSSLSocketAcceptor < ThreadedSSLSocketAcceptorBase; end

	class SocketInitiator < SocketInitiatorBase
		# Kept before super, as KeepsArguments keeps its own: once super has begun,
		# nothing is written to the transport but start()'s record of its thread.
		def initialize( application, storeFactory, settings, logFactory = nil )
			@application = application;
			@storeFactory = storeFactory;
			@settings = settings;
			@logFactory = logFactory
			if( logFactory == nil )
				super( application, storeFactory, settings )
			else
				super( application, storeFactory, settings, logFactory )
			end
		end
	end

	class SocketAcceptor < SocketAcceptorBase
		# Kept before super, as KeepsArguments keeps its own: once super has begun,
		# nothing is written to the transport but start()'s record of its thread.
		def initialize( application, storeFactory, settings, logFactory = nil )
			@application = application;
			@storeFactory = storeFactory;
			@settings = settings;
			@logFactory = logFactory
			if( logFactory == nil )
				super( application, storeFactory, settings )
			else
				super( application, storeFactory, settings, logFactory )
			end
		end
	end
end