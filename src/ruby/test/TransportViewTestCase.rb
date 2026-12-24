require 'quickfix_ruby'
require 'test/unit'
require 'weakref'

# What a transport hands out of itself -- a Session from lookupSession, registerSession or getSession, and its log --
# points into the transport. Each such view holds its transport, so the GC never frees one a view can reach; deleting
# the transport, as at exit, ends its views first; and a constructor that raises ends those of the sessions it had
# made: using one then raises ObjectPreviouslyDeleted instead of reaching freed memory (#197). What a transport was
# made with is returned as the very object, and getSessionSettings as a copy. None of these transports is started,
# so none listens or connects.
#
# A lookup runs without the GVL, so its transport can be made, deleted or collected on another thread between any two
# of its steps. A Session it then handed out outlived its transport, and a call through it read freed memory
# (GHSA-pj86-5g8j-376h). The tests with a held lookup stop it at one step, let the other thread go on to one of its
# own, and check that the lookup returns nil, or a view that holds its transport.
class TransportViewTestCase < Test::Unit::TestCase
	CERTS = File.expand_path('../../../bin/cfg/certs', __dir__)
	TRANSPORTS = [Quickfix::SocketAcceptor, Quickfix::SocketInitiator, Quickfix::ThreadedSocketAcceptor,
	              Quickfix::ThreadedSocketInitiator, Quickfix::SSLSocketAcceptor, Quickfix::SSLSocketInitiator,
	              Quickfix::ThreadedSSLSocketAcceptor, Quickfix::ThreadedSSLSocketInitiator]

	# With take, keeps a view of each session it is told of, from onCreate.
	class App < Quickfix::Application
		attr_reader :taken

		def initialize(take = false)
			super()
			@take = take
			@taken = []
		end

		def onCreate(sessionID)
			@taken << Quickfix::Session.lookupSession(sessionID) if @take
		end

		def onLogon(sessionID); end
		def onLogout(sessionID); end
		def toAdmin(message, sessionID); end
		def fromAdmin(message, sessionID); end
		def toApp(message, sessionID); end
		def fromApp(message, sessionID); end
	end

	class CountingLog < Quickfix::Log
		attr_reader :events

		def initialize; super(); @events = []; end
		def clear; end
		def backup; end
		def onIncoming(s); end
		def onOutgoing(s); end
		def onEvent(s); @events << s; end
	end

	class CountingLogFactory < Quickfix::LogFactory
		attr_reader :logs

		def initialize; super; @logs = []; end
		def create(*args); log = CountingLog.new; @logs << log; log; end
		def destroy(log); end
	end

	def short(transport)
		transport.name.split('::').last
	end

	# Settings for transport, a class, with a session from each sender to TV.
	def settings(transport, *senders)
		ssl = short(transport).include?('SSL')
		text = "[DEFAULT]\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
		if transport < Quickfix::Acceptor
			text += "ConnectionType=acceptor\nSocketAcceptPort=1\n"
			text += "ServerCertificateFile=#{CERTS}/127_0_0_1_server.crt\n" \
				"ServerCertificateKeyFile=#{CERTS}/127_0_0_1_server.key\n" if ssl
		else
			text += "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=1\nHeartBtInt=30\n"
			text += "CertificationAuthoritiesFile=#{CERTS}/certs/cacert.pem\n" \
				"ClientCertificateFile=#{CERTS}/127_0_0_1_client.crt\n" \
				"ClientCertificateKeyFile=#{CERTS}/127_0_0_1_client.key\n" if ssl
		end
		senders.each { |sender| text += "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=TV\n" }
		result = Quickfix::SessionSettings.new
		result.setFromString(text)
		result
	end

	def sessionID(sender)
		Quickfix::SessionID.new('FIX.4.2', sender, 'TV')
	end

	# A message's text from sender to TV, which lookupSession's string overload reads the session from.
	def header(sender)
		message = Quickfix::Message.new
		message.getHeader.setField(Quickfix::BeginString.new('FIX.4.2'))
		message.getHeader.setField(Quickfix::SenderCompID.new(sender))
		message.getHeader.setField(Quickfix::TargetCompID.new('TV'))
		message.getHeader.setField(Quickfix::MsgType.new('0'))
		message.toString
	end

	def owner(view)
		view.instance_variable_get(:@quickfixOwner)
	end

	def assert_ended(view, message = nil)
		error = assert_raise_kind_of(*[RuntimeError, message].compact) do
			view.is_a?(Quickfix::Session) ? view.getSessionID : view.onEvent('ended')
		end
		assert_equal('ObjectPreviouslyDeleted', error.class.name, message)
	end

	def test_views_end_with_their_transport
		TRANSPORTS.each do |transport|
			sender = "V#{short(transport)}"
			id = sessionID(sender)
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
			sessions = { 'lookupSession' => Quickfix::Session.lookupSession(id),
			             'lookupSession(string)' => Quickfix::Session.lookupSession(header(sender), false),
			             'registerSession' => Quickfix::Session.registerSession(id),
			             'getSession' => made.getSession(id) }
			log = made.getLog
			sessions.each do |name, view|
				assert_equal(sender, view.getSessionID.getSenderCompID.getValue, "#{transport}: #{name}")
			end
			log.onEvent('alive')
			assert(Quickfix._destroyTransport(made), transport.to_s)
			sessions.each { |name, view| assert_ended(view, "#{transport}: #{name}") }
			assert_ended(log, "#{transport}: getLog")
		end
	end

	def test_views_hold_their_transport
		TRANSPORTS.each do |transport|
			sender = "VH#{short(transport)}"
			id = sessionID(sender)
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
			{ 'lookupSession' => Quickfix::Session.lookupSession(id), 'registerSession' => Quickfix::Session.registerSession(id),
			  'getSession' => made.getSession(id), 'getLog' => made.getLog }.each do |name, view|
				assert(owner(view).equal?(made), "#{transport}: #{name}")
			end
			assert(Quickfix._destroyTransport(made), transport.to_s)
		end
	end

	# Each view is kept under a number of its own, and the transports' sessions under their addresses.
	def test_views_are_kept_under_numbers
		made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                    settings(Quickfix::SocketAcceptor, 'VNUM'))
		views = [Quickfix::Session.lookupSession(sessionID('VNUM')), made.getSession(sessionID('VNUM')), made.getLog]
		[Quickfix::TransportViews::SESSIONS, Quickfix::TransportViews::LOGS,
		 Quickfix::TransportViews::OWNERS].each do |map|
			keys = map.keys
			assert(keys.all?(Integer), keys.map(&:class).uniq.inspect)
		end
		views.each { |view| assert(Quickfix::TransportViews::SESSIONS.values.include?(view) ||
		                           Quickfix::TransportViews::LOGS.values.include?(view)) }
		assert(Quickfix._destroyTransport(made))
		views.each { |view| assert_ended(view) }
	end

	def test_a_transports_sessions_are_made_until_it_is_deleted
		TRANSPORTS.each_with_index do |transport, i|
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, "VMADE#{i}"))
			sessions = Quickfix._sessionAddresses(made)
			assert_equal(1, sessions.size, short(transport))
			assert(sessions.all? { |address| Quickfix._madeSession(address) }, short(transport))
			frees = Quickfix._frees
			assert(Quickfix._destroyTransport(made))
			assert(sessions.none? { |address| Quickfix._madeSession(address) }, short(transport))
			assert_operator(Quickfix._frees, :>, frees, short(transport))
		end
	end

	def test_a_collected_transports_sessions_are_no_longer_made
		# Made on a thread of its own, whose stack is gone once it ends, so that nothing holds the transport.
		sessions = Thread.new do
			made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
			                                    settings(Quickfix::SocketAcceptor, 'VFREE'))
			Quickfix._sessionAddresses(made)
		end.value
		assert_equal(1, sessions.size)
		assert(sessions.all? { |address| Quickfix._madeSession(address) })
		frees = Quickfix._frees
		3.times { GC.start(full_mark: true, immediate_sweep: true) }
		assert_nil(Quickfix::Session.lookupSession(sessionID('VFREE')))
		assert(sessions.none? { |address| Quickfix._madeSession(address) })
		assert_operator(Quickfix._frees, :>, frees)
	end

	# Calls probe from the first destroy, which the delete makes for its first session's log, while its second
	# session is still made and registered.
	class ProbingLogFactory < Quickfix::LogFactory
		attr_accessor :probe
		attr_reader :seen

		def create(*args); CountingLog.new; end

		def destroy(log)
			probe, @probe = @probe, nil
			@seen = probe.call if probe
		end
	end

	def test_what_a_delete_will_free_is_dying_until_it_returns
		TRANSPORTS.each_with_index do |transport, i|
			second = sessionID("VDB#{i}")
			factory = ProbingLogFactory.new
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, "VDA#{i}", "VDB#{i}"),
			                     factory)
			addresses = Quickfix._transportAddresses(made)
			address = Quickfix._viewAddress(Quickfix::Session.lookupSession(second))
			assert(addresses.include?(address), short(transport))
			assert_equal(0, Quickfix._dyingAt(address), short(transport))
			factory.probe = lambda do
				[Quickfix._dyingAt(address), Quickfix._dyingElsewhere(address),
				 Thread.new { Quickfix._dyingElsewhere(address) }.value, Quickfix::Session.lookupSession(second),
				 Thread.new { Quickfix::Session.lookupSession(second) }.value]
			end
			assert(Quickfix._destroyTransport(made), short(transport))
			dying, here, there, own, other = factory.seen
			assert_equal(1, dying, short(transport))
			assert_equal(0, here, "#{short(transport)}: elsewhere, from the deleting thread")
			assert_equal(1, there, "#{short(transport)}: elsewhere, from another thread")
			assert(owner(own).equal?(made), "#{short(transport)}: the deleting thread's")
			assert_ended(own, short(transport))
			assert_nil(other, "#{short(transport)}: another thread's")
			assert(addresses.all? { |each| Quickfix._dyingAt(each).zero? }, short(transport))
			assert(addresses.all? { |each| Quickfix._dyingElsewhere(each).zero? }, short(transport))
		end
	end

	# Runs the block a thread armed for a step at that thread's next pass of it, or at the one after skip more, once.
	# The steps are found, once a lookup has found its session and before its view is kept; owner, once keep has read
	# the session's transport; delete, once a delete has ended the views it knew of and before the C++ delete; and
	# freed, once a delete or a constructor that raised has freed its sessions and before their views are ended.
	module Step
		class << self
			def arm(step, skip = 0, &block)
				@armed = { thread: Thread.current, step: step, skip: skip, block: block }
			end

			def disarm
				@armed = nil
			end

			def reached(step)
				armed = @armed
				return unless armed && armed[:step] == step && armed[:thread].equal?(Thread.current)
				return if (armed[:skip] -= 1) >= 0
				@armed = nil
				armed[:block].call
			end
		end

		module Views
			def keep(view, owner, views)
				Step.reached(:found)
				super
			end

			def sessionsFreed
				Step.reached(:freed)
				super
			end
		end
		Quickfix::TransportViews.singleton_class.prepend(Views)

		module Owners
			def [](address)
				owner = super
				Step.reached(:owner)
				owner
			end
		end
		Quickfix::TransportViews::OWNERS.singleton_class.prepend(Owners)

		module Deletes
			def _destroyInitiator(transport)
				Step.reached(:delete)
				super
			end

			def _destroyAcceptor(transport)
				Step.reached(:delete)
				super
			end
		end
		Quickfix.singleton_class.prepend(Deletes)
	end

	# The static lookups of sender's session, and the keep of each that a test holds: registerSession looks the session
	# up, and keeps a view of it, before it registers it.
	LOOKUPS = {
		'lookupSession' => [0, ->(test, sender) { Quickfix::Session.lookupSession(test.sessionID(sender)) }],
		'lookupSession(string)' =>
			[0, ->(test, sender) { Quickfix::Session.lookupSession(test.header(sender), false) }],
		'registerSession, before it registers' =>
			[0, ->(test, sender) { Quickfix::Session.registerSession(test.sessionID(sender)) }],
		'registerSession' => [1, ->(test, sender) { Quickfix::Session.registerSession(test.sessionID(sender)) }]
	}

	# Makes a transport, with a session from sender, that nothing holds, and returns its sessions' addresses: made on a
	# thread of its own, whose stack is gone once it ends.
	def dropped(transport, sender)
		Thread.new do
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
			Quickfix._sessionAddresses(made)
		end.value
	end

	def test_a_lookup_whose_session_is_freed_before_its_view_is_kept_returns_nil
		[Quickfix::SocketAcceptor, Quickfix::SocketInitiator].each do |transport|
			LOOKUPS.each_with_index do |(name, (skip, lookup)), i|
				what = "#{short(transport)}: #{name}"
				# Deleted there.
				sender = "VFD#{i}#{short(transport)}"
				made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
				Step.arm(:found, skip) { made.close }
				assert_nil(lookup.call(self, sender), "#{what}, deleted")
				assert(Quickfix._released(made), "#{what}: the delete was made")
				assert_false(Quickfix::Session.isSessionRegistered(sessionID(sender)), "#{what}: left registered")
				# Collected there.
				sender = "VFC#{i}#{short(transport)}"
				addresses = dropped(transport, sender)
				Step.arm(:found, skip) { 3.times { GC.start(full_mark: true, immediate_sweep: true) } }
				assert_nil(lookup.call(self, sender), "#{what}, collected")
				assert(addresses.none? { |address| Quickfix._liveSessions.include?(address) }, "#{what}: collected")
				# Nothing there: a view.
				sender = "VFN#{i}#{short(transport)}"
				made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
				Step.arm(:found, skip) {}
				view = lookup.call(self, sender)
				assert(owner(view).equal?(made), what)
				made.close
				assert_ended(view, what)
			end
		end
	ensure
		Step.disarm
	end

	def test_a_lookup_between_a_collections_mark_and_its_sweep_returns_nil
		# Once the GC has marked, OWNERS no longer has a transport it found unreachable, but the transport's sessions
		# exist until the sweep frees it, which a view could not prevent. A round misses only if the GC kept the
		# transport, whose view then holds it, or had swept it already.
		between = 0
		holdingNothing = []
		20.times do |i|
			sender = "VMS#{i}"
			address = dropped(Quickfix::SocketAcceptor, sender).first
			GC.start(full_mark: true, immediate_sweep: false)
			view = Quickfix::Session.lookupSession(sessionID(sender))
			if view
				holdingNothing << sender unless owner(view)
			elsif Quickfix._liveSessions.include?(address)
				between += 1
			end
		end
		assert_equal([], holdingNothing)
		assert_operator(between, :>, 0, 'no lookup was made between the mark and the sweep: the test proves nothing')
	ensure
		GC.start(full_mark: true, immediate_sweep: true)
	end

	def test_a_lookup_that_meets_a_delete_returns_nil
		# The lookup has found its session when another thread begins to delete the transport, and keeps its view once
		# that thread has ended the views it knew of: before the C++ delete, or after it and before it ends views again.
		[Quickfix::SocketAcceptor, Quickfix::SocketInitiator].each do |transport|
			{ delete: 'before the C++ delete', freed: 'after the C++ delete' }.each do |step, name|
				what = "#{short(transport)}, #{name}"
				sender = "VDS#{step}#{short(transport)}"
				made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
				reached = Queue.new
				looked = Queue.new
				deleting = nil
				Step.arm(:found) do
					deleting = Thread.new do
						Step.arm(step) { reached << true; looked.pop(timeout: 30) }
						Quickfix._destroyTransport(made)
					end
					assert_not_nil(reached.pop(timeout: 30), "#{what}: the delete got there")
				end
				view = Quickfix::Session.lookupSession(sessionID(sender))
				looked << true
				assert(deleting.value, "#{what}: deleted")
				assert_nil(view, what)
			end
		end
	ensure
		Step.disarm
	end

	# Raises Raised from the TransportViews.endAt countdown calls from now, once.
	module RaisingEndAt
		class Raised < StandardError; end

		class << self
			attr_accessor :countdown
		end

		def endAt(addresses)
			if RaisingEndAt.countdown && (RaisingEndAt.countdown -= 1).zero?
				RaisingEndAt.countdown = nil
				raise Raised
			end
			super
		end
	end
	Quickfix::TransportViews.singleton_class.prepend(RaisingEndAt)

	def test_nothing_is_left_dying_when_a_delete_raises
		# The first end comes before the delete, which is then not made: the transport lives on, its session owned.
		# The second comes after it, in the ensure, whose block is run again (Quickfix._uninterrupted): it still lets
		# the owners go, and the end's exception is raised after.
		[1, 2].each do |countdown|
			sender = "VR#{countdown}"
			made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
			                                    settings(Quickfix::SocketAcceptor, sender))
			addresses = Quickfix._transportAddresses(made)
			sessions = Quickfix._sessionAddresses(made)
			RaisingEndAt.countdown = countdown
			assert_raise(RaisingEndAt::Raised, countdown.to_s) { Quickfix._destroyTransport(made) }
			assert(addresses.all? { |address| Quickfix._dyingAt(address).zero? }, countdown.to_s)
			assert(addresses.all? { |address| Quickfix._dyingElsewhere(address).zero? }, countdown.to_s)
			view = Quickfix::Session.lookupSession(sessionID(sender))
			if countdown == 1
				assert(owner(view).equal?(made), countdown.to_s)
				assert(Quickfix._destroyTransport(made))
				assert_ended(view)
			else
				assert_nil(view, countdown.to_s)
				assert(sessions.none? { |address| Quickfix::TransportViews::OWNERS[address].equal?(made) }, countdown.to_s)
			end
		end
	ensure
		RaisingEndAt.countdown = nil
	end

	def test_a_view_holds_its_transport
		# Made on a thread of its own, whose stack is gone once it ends, so that only the view can hold the transport.
		view, weak = Thread.new do
			made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
			                                    settings(Quickfix::SocketAcceptor, 'VHOLD'))
			[made.getSession(sessionID('VHOLD')), WeakRef.new(made)]
		end.value
		3.times { GC.start(full_mark: true, immediate_sweep: true) }
		assert(weak.weakref_alive?)
		assert_equal('VHOLD', view.getSessionID.getSenderCompID.getValue)
		assert(Quickfix._destroyTransport(weak.__getobj__))
		assert_ended(view)
	end

	def test_a_view_onCreate_took_gets_its_transport
		app = App.new(true)
		made = Quickfix::SocketInitiator.new(app, Quickfix::MemoryStoreFactory.new,
		                                     settings(Quickfix::SocketInitiator, 'VOWN'))
		assert_equal(1, app.taken.size)
		assert(owner(app.taken[0]).equal?(made))
		assert(Quickfix._destroyTransport(made))
		assert_ended(app.taken[0])
	end

	def test_a_failed_constructor_ends_the_views_onCreate_took
		TRANSPORTS.each do |transport|
			# VB exists already, so a transport with VA and VB makes VA, whose onCreate takes a view of it, and then
			# raises at VB, freeing VA.
			first = "VB#{short(transport)}"
			second = "VA#{short(transport)}"
			holder = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, first))
			live = Quickfix::Session.lookupSession(sessionID(first))
			app = App.new(true)
			assert_raise(Quickfix::ConfigError, transport.to_s) do
				transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, second, first))
			end
			assert_equal(1, app.taken.size, transport.to_s)
			assert_nil(owner(app.taken[0]), transport.to_s)
			assert_ended(app.taken[0], transport.to_s)
			assert_nil(Quickfix::Session.lookupSession(sessionID(second)), transport.to_s)
			# A view of a session that still exists is left alone.
			assert_equal(first, live.getSessionID.getSenderCompID.getValue, transport.to_s)
			assert(Quickfix._destroyTransport(holder), transport.to_s)
			assert_ended(live, transport.to_s)
		end
	end

	# From onCreate, looks the session up on its own thread, and on another, where it also registers it, and keeps what
	# each returned or raised.
	class BothThreadsApp < App
		attr_reader :seen

		def initialize
			super()
			@seen = []
		end

		def onCreate(sessionID)
			@seen << [lookup(sessionID), *Thread.new { [lookup(sessionID), register(sessionID)] }.value]
		end

		def lookup(sessionID)
			Quickfix::Session.lookupSession(sessionID)
		rescue StandardError => e
			e
		end

		def register(sessionID)
			Quickfix::Session.registerSession(sessionID)
		rescue StandardError => e
			e
		end
	end

	def test_what_a_constructor_is_making_is_handed_out_only_on_its_thread
		TRANSPORTS.each do |transport|
			name = short(transport)
			# VCB exists already, so a transport with VCA and VCB makes VCA and then raises at VCB, freeing VCA.
			existing = "VCB#{name}"
			making = "VCA#{name}"
			holder = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, existing))
			app = BothThreadsApp.new
			assert_raise(Quickfix::ConfigError, name) do
				transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, making, existing))
			end
			assert_equal(1, app.seen.size, name)
			own, other, registered = app.seen[0]
			assert_kind_of(Quickfix::Session, own, "#{name}: the constructor's thread")
			assert_ended(own, name)
			assert_nil(other, "#{name}: another thread")
			assert_nil(registered, "#{name}: registered on another thread")
			assert_equal([0, 0, 0], Quickfix._constructions, name)
			# One that returns: from then on, what it made is handed out on any thread, and was not registered meanwhile.
			app = BothThreadsApp.new
			made = transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, making))
			assert_equal(1, app.seen.size, name)
			own, other, registered = app.seen[0]
			assert(owner(own).equal?(made), "#{name}: the constructor's thread")
			assert_nil(other, "#{name}: another thread")
			assert_nil(registered, "#{name}: registered on another thread")
			assert_false(Quickfix::Session.isSessionRegistered(sessionID(making)), "#{name}: left registered")
			assert_equal([0, 0, 0], Quickfix._constructions, name)
			view = Thread.new { Quickfix::Session.lookupSession(sessionID(making)) }.value
			assert(owner(view).equal?(made), name)
			assert(Quickfix._destroyTransport(made), name)
			assert_ended(own, name)
			assert_ended(view, name)
			assert(Quickfix._destroyTransport(holder), name)
		end
	end

	# From onCreate, looks up each sender's session, and keeps what it found or what the lookup raised.
	class LookingApp < App
		attr_reader :seen

		def initialize(*senders)
			super()
			@senders = senders
			@seen = []
		end

		def onCreate(sessionID)
			@seen << @senders.map do |sender|
				Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', sender, 'TV'))
			rescue StandardError => e
				e
			end
		end
	end

	# From onCreate, has make called on another thread, and keeps what it returned or raised.
	class MakingApp < App
		attr_reader :made

		def initialize(&make)
			super()
			@make = make
			@made = []
		end

		def onCreate(sessionID)
			@made << Thread.new { @make.call }.value
		rescue StandardError => e
			@made << e
		end
	end

	def test_what_a_constructor_is_making_is_not_handed_out_to_another
		TRANSPORTS.each do |transport|
			name = short(transport)
			making = "VXA#{name}"
			other = "VXB#{name}"
			# While transport makes VXA, another thread makes a SocketInitiator with VXB, whose onCreate looks up both.
			looking = LookingApp.new(making, other)
			app = MakingApp.new do
				Quickfix::SocketInitiator.new(looking, Quickfix::MemoryStoreFactory.new,
				                              settings(Quickfix::SocketInitiator, other))
			end
			made = transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, making))
			assert_equal(1, app.made.size, name)
			second = app.made[0]
			assert_kind_of(Quickfix::SocketInitiator, second, name)
			assert_equal(1, looking.seen.size, name)
			theirs, its = looking.seen[0]
			assert_nil(theirs, "#{name}: the other constructor's session")
			assert(owner(its).equal?(second), "#{name}: its own session")
			assert_equal([0, 0, 0], Quickfix._constructions, name)
			assert(Quickfix._destroyTransport(second), name)
			assert(Quickfix._destroyTransport(made), name)
			assert_ended(its, name)
		end
	end

	# Calls the block it was made with from each onCreate.
	class CallingApp < App
		def initialize(&call)
			super()
			@call = call
		end

		def onCreate(sessionID)
			@call.call(sessionID)
		end
	end

	def test_a_lookup_that_began_before_its_transport_was_made_holds_it
		# Another thread's lookup, from onCreate, reads OWNERS before its transport is in it, and goes on once the
		# constructor has returned. Its view was kept before that read, so the constructor's end gave it its owner; kept
		# after it, the view would have held nothing.
		TRANSPORTS.each do |transport|
			name = short(transport)
			read = Queue.new
			returned = Queue.new
			looking = nil
			app = CallingApp.new do |id|
				looking = Thread.new do
					Step.arm(:owner) { read << true; returned.pop(timeout: 30) }
					Quickfix::Session.lookupSession(id)
				end
				read.pop(timeout: 30)
			end
			made = transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, "VLB#{name}"))
			returned << true
			view = looking.value
			assert(owner(view).equal?(made), name)
			made.close
			assert_ended(view, name)
		end
	ensure
		Step.disarm
	end

	# Holds the thread set here at the next Quickfix._sessionAddresses it calls, once: in a transport's constructor, once
	# C++ has made the transport and before its sessions are made in Ruby. Hands the transport over through held, and
	# waits for release.
	module HeldConstruction
		class << self
			attr_accessor :thread, :held, :release
		end

		def _sessionAddresses(transport)
			if HeldConstruction.thread.equal?(Thread.current)
				HeldConstruction.thread = nil
				HeldConstruction.held << transport
				HeldConstruction.release.pop
			end
			super
		end
	end
	Quickfix.singleton_class.prepend(HeldConstruction)

	def test_a_transport_is_not_deleted_until_its_constructor_is_done
		TRANSPORTS.each do |transport|
			name = short(transport)
			sender = "VD#{name}"
			HeldConstruction.held = Queue.new
			HeldConstruction.release = Queue.new
			constructing = Thread.new do
				HeldConstruction.thread = Thread.current
				transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, sender))
			end
			made = nil
			begin
				made = HeldConstruction.held.pop(timeout: 30)
				assert_not_nil(made, "#{name}: the constructor was not held")
				assert(Quickfix::KeepsArguments::CONSTRUCTING.key?(made), name)
				assert_false(Quickfix._destroyTransport(made), "#{name}: deleted while constructing")
				assert_nil(Quickfix::Session.lookupSession(sessionID(sender)), "#{name}: handed out while constructing")
			ensure
				HeldConstruction.release << true
			end
			assert(constructing.value.equal?(made), name)
			assert_equal([0, 0, 0], Quickfix._constructions, name)
			assert_false(Quickfix::KeepsArguments::CONSTRUCTING.key?(made), name)
			view = Quickfix::Session.lookupSession(sessionID(sender))
			assert(owner(view).equal?(made), name)
			assert(Quickfix._destroyTransport(made), name)
			assert_ended(view, name)
		end
	ensure
		HeldConstruction.thread = nil
	end

	class Landed < StandardError; end

	def test_a_raise_into_a_constructors_end_waits_for_it
		# VWB exists already, so a transport with VWA and VWB makes VWA, whose onCreate takes a view of it, and then
		# raises at VWB, freeing VWA. A raise into the constructing thread, as its ensure counts that free, waits until
		# the view is ended: delivered there, it left the view live over the freed session.
		holder = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                      settings(Quickfix::SocketAcceptor, 'VWB'))
		app = App.new(true)
		frees = Quickfix._frees
		Step.arm(:freed) do
			constructing = Thread.current
			Thread.new { constructing.raise(Landed) }.join
			Thread.pass until Thread.pending_interrupt?
		end
		assert_raise(Landed) do
			Quickfix::SocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new,
			                             settings(Quickfix::SocketAcceptor, 'VWA', 'VWB'))
		end
		assert_operator(Quickfix._frees, :>, frees)
		assert_equal(1, app.taken.size)
		assert_ended(app.taken[0])
		assert_equal([0, 0, 0], Quickfix._constructions)
		assert(Quickfix._destroyTransport(holder))
	ensure
		Step.disarm
	end

	# Raises Raised from the next TransportViews.endDangling, once.
	module RaisingEndDangling
		class Raised < StandardError; end

		class << self
			attr_accessor :armed
		end

		def endDangling
			if RaisingEndDangling.armed
				RaisingEndDangling.armed = false
				raise Raised
			end
			super
		end
	end
	Quickfix::TransportViews.singleton_class.prepend(RaisingEndDangling)

	# Raises once, after the delete, at a construction's end.
	module RaisingConstructingDelete
		class Raised < StandardError; end

		class << self
			attr_accessor :armed
		end

		def delete(key)
			deleted = super
			if RaisingConstructingDelete.armed
				RaisingConstructingDelete.armed = false
				raise Raised
			end
			deleted
		end
	end
	Quickfix::KeepsArguments::CONSTRUCTING.singleton_class.prepend(RaisingConstructingDelete)

	def test_nothing_is_left_constructing_when_a_constructors_end_raises
		# VEB exists already, so a transport with VEA and VEB raises at VEB, and its ensure ends VEA's views: run again
		# after the end raised (Quickfix._uninterrupted), whose exception is raised after.
		holder = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                      settings(Quickfix::SocketAcceptor, 'VEB'))
		app = App.new(true)
		RaisingEndDangling.armed = true
		assert_raise(RaisingEndDangling::Raised) do
			Quickfix::SocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new,
			                             settings(Quickfix::SocketAcceptor, 'VEA', 'VEB'))
		end
		assert_equal(1, app.taken.size)
		assert_ended(app.taken[0])
		assert_equal([0, 0, 0], Quickfix._constructions)
		assert_empty(Quickfix::KeepsArguments::CONSTRUCTING)
		assert(Quickfix._destroyTransport(holder))
	ensure
		RaisingEndDangling.armed = false
	end

	def test_nothing_is_left_constructing_when_ending_a_construction_raises
		# VED exists already, so the constructor raises; its end is run again after the delete raised
		# (Quickfix._uninterrupted), whose exception is raised after.
		holder = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                      settings(Quickfix::SocketAcceptor, 'VED'))
		RaisingConstructingDelete.armed = true
		assert_raise(RaisingConstructingDelete::Raised) do
			Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
			                             settings(Quickfix::SocketAcceptor, 'VEC', 'VED'))
		end
		assert_equal([0, 0, 0], Quickfix._constructions)
		assert_empty(Quickfix::KeepsArguments::CONSTRUCTING)
		assert(Quickfix._destroyTransport(holder))
	ensure
		RaisingConstructingDelete.armed = false
	end

	def test_a_block_run_uninterrupted_is_run_again_until_it_ends
		runs = 0
		raised = assert_raise(RuntimeError) do
			Quickfix._uninterrupted do
				runs += 1
				raise "run #{runs}" if runs < 3
			end
		end
		assert_equal(3, runs)
		assert_equal('run 1', raised.message)
		assert_equal(:ended, Quickfix._uninterrupted { :ended })
	end

	def test_a_block_run_uninterrupted_is_run_again_with_the_error_cleared
		seen = []
		assert_raise(RuntimeError) do
			Quickfix._uninterrupted do
				seen << $!
				raise 'once' if seen.size == 1
			end
		end
		assert_equal([nil, nil], seen)
	end

	def test_a_block_run_uninterrupted_that_always_raises_is_run_a_hundred_times
		runs = 0
		raised = assert_raise(RuntimeError) { Quickfix._uninterrupted { raise "run #{runs += 1}" } }
		assert_equal(100, runs)
		assert_equal('run 1', raised.message)
	end

	def test_a_throw_out_of_a_block_run_uninterrupted_goes_on_at_once
		runs = 0
		thrown = catch(:out) do
			Quickfix._uninterrupted do
				runs += 1
				throw :out, :thrown
			end
		end
		assert_equal(:thrown, thrown)
		assert_equal(1, runs)
	end

	def test_a_block_run_uninterrupted_defers_an_interrupt_to_its_end
		runs = 0
		main = Thread.current
		raised = assert_raise(RuntimeError) do
			Quickfix._uninterrupted do
				runs += 1
				Thread.new { main.raise(RuntimeError, 'from another thread') }.join
			end
		end
		assert_equal(1, runs)
		assert_equal('from another thread', raised.message)
	end

	def test_a_construction_is_counted_once_and_ended_once
		told = [nil]
		2.times { Quickfix._constructionStarted(told) }
		assert_equal([1, 1, 0], Quickfix._constructions)
		2.times { Quickfix._constructionEnded(told) }
		assert_equal([0, 0, 0], Quickfix._constructions)
		assert_equal([nil], told)
	ensure
		Quickfix._constructionEnded(told)
	end

	def test_a_deletes_marks_are_made_once_and_ended_once
		# Addresses no session can have; another delete's marks of them are left alone.
		addresses = [8, 16]
		mine = [nil]
		other = [nil]
		2.times { Quickfix._dying(addresses, mine) }
		Quickfix._dying(addresses, other)
		assert_equal([2, 2], addresses.map { |address| Quickfix._dyingAt(address) })
		2.times { Quickfix._dyingOver(addresses, mine) }
		assert_equal([1, 1], addresses.map { |address| Quickfix._dyingAt(address) })
		assert_equal([nil], mine)
		Quickfix._dyingOver(addresses, other)
		assert_equal([0, 0], addresses.map { |address| Quickfix._dyingAt(address) })
	ensure
		Quickfix._dyingOver(addresses, mine)
		Quickfix._dyingOver(addresses, other)
	end

	def self.variables(object)
		object.instance_variables.to_h { |name| [name, object.instance_variable_get(name)] }
	end

	def assert_same_variables(before, after, message)
		assert_equal(before.keys.sort, after.keys.sort, message)
		before.each { |name, value| assert(after[name].equal?(value), "#{message}: #{name}") }
	end

	# What the binding keeps of a transport from its constructor's super on, and of the thread deleting it, is kept
	# elsewhere: closing it changes neither.
	def test_close_leaves_the_transport_and_its_thread_as_they_were
		TRANSPORTS.each_with_index do |transport, i|
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, "VCL#{i}"))
			before = TransportViewTestCase.variables(made)
			# On a thread of its own, so that its variables are this test's alone.
			variables = Thread.new do
				made.close
				Thread.current.thread_variables
			end.value
			assert_same_variables(before, TransportViewTestCase.variables(made), short(transport))
			assert_empty(variables, short(transport))
			assert_nil(made.close, "#{short(transport)}: closed again")
		end
	end

	# From onCreate, keeps the instance variables of what made returns, once.
	class SnapshotApp < App
		attr_reader :snapshot

		def initialize(&made)
			super()
			@made = made
		end

		def onCreate(sessionID)
			@snapshot ||= TransportViewTestCase.variables(@made.call)
		end
	end

	def test_a_transport_has_what_it_keeps_before_its_sessions_are_made
		TRANSPORTS.each_with_index do |transport, i|
			made = nil
			# Hands itself out before super, as a subclass can.
			subclass = Class.new(transport) do
				define_method(:initialize) do |*args|
					made = self
					super(*args)
				end
			end
			app = SnapshotApp.new { made }
			assert(subclass.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, "VKP#{i}")).equal?(made))
			assert_not_nil(app.snapshot, short(transport))
			assert_same_variables(app.snapshot, TransportViewTestCase.variables(made), short(transport))
			assert(Quickfix._destroyTransport(made), short(transport))
		end
	end

	# What the binding wrote on a transport, or on the thread closing it, raised FrozenError once a script had frozen
	# either, and cut short what followed: views left live over freed sessions, or a session with no transport to hold.
	def test_close_deletes_a_frozen_transport_and_ends_its_views
		TRANSPORTS.each do |transport|
			name = short(transport)
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new, settings(transport, "VZC#{name}"))
			view = Quickfix::Session.lookupSession(sessionID("VZC#{name}"))
			sessions = Quickfix._sessionAddresses(made)
			made.freeze
			assert_nil(made.close, name)
			assert(Quickfix._released(made), name)
			assert_ended(view, name)
			assert_nil(Quickfix::Session.lookupSession(sessionID("VZC#{name}")), name)
			assert(sessions.none? { |address| Quickfix::TransportViews::OWNERS[address].equal?(made) }, name)
			assert_nil(made.close, "#{name}: closed again")
		end
	end

	def test_a_view_the_delete_of_a_frozen_transport_hands_out_ends_with_it
		TRANSPORTS.each do |transport|
			name = short(transport)
			factory = ProbingLogFactory.new
			made = transport.new(App.new, Quickfix::MemoryStoreFactory.new,
			                     settings(transport, "VZOA#{name}", "VZOB#{name}"), factory)
			factory.probe = -> { Quickfix::Session.lookupSession(sessionID("VZOB#{name}")) }
			made.freeze
			assert_nil(made.close, name)
			assert_not_nil(factory.seen, "#{name}: the delete's own lookup")
			assert_ended(factory.seen, name)
		end
	end

	def test_a_frozen_thread_closes_a_transport
		made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                    settings(Quickfix::SocketAcceptor, 'VZT'))
		view = Quickfix::Session.lookupSession(sessionID('VZT'))
		raised = Thread.new do
			Thread.current.freeze
			made.close
			nil
		rescue StandardError => e
			e
		end.value
		assert_nil(raised)
		assert(Quickfix._released(made))
		assert_ended(view)
	end

	def test_a_transport_frozen_while_its_constructor_runs_is_made_and_owned
		TRANSPORTS.each do |transport|
			name = short(transport)
			made = nil
			# Hands itself out before super, as a subclass can.
			subclass = Class.new(transport) do
				define_method(:initialize) do |*args|
					made = self
					super(*args)
				end
			end
			app = CallingApp.new { made.freeze }
			subclass.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, "VZK#{name}"))
			assert(made.frozen?, name)
			assert_equal([0, 0, 0], Quickfix._constructions, name)
			assert_not_nil(made.getMessageStoreFactory, name)
			view = Quickfix::Session.lookupSession(sessionID("VZK#{name}"))
			assert(owner(view).equal?(made), name)
			assert_nil(made.close, name)
			assert_ended(view, name)
		end
	end

	def test_views_frozen_before_their_transport_is_made_are_ended
		# They cannot be given their transport, which they would then not hold. The other sessions' views are.
		TRANSPORTS.each do |transport|
			name = short(transport)
			senders = %w[VZV1 VZV2 VZV3].map { |sender| sender + name }
			kept = []
			app = CallingApp.new do |id|
				kept << Quickfix::Session.lookupSession(id)
				kept.last.freeze unless kept.size == 2
			end
			made = transport.new(app, Quickfix::MemoryStoreFactory.new, settings(transport, *senders))
			assert_equal(3, kept.size, name)
			assert_ended(kept[0], name)
			assert(owner(kept[1]).equal?(made), name)
			assert_ended(kept[2], name)
			again = senders.map { |sender| Quickfix::Session.lookupSession(sessionID(sender)) }
			assert(again.all? { |view| owner(view).equal?(made) }, name)
			made.close
		end
	end

	def test_a_frozen_transport_does_not_start
		# Its thread cannot be recorded, so no close() would wait for it. An initiator's block() runs until stopped, its
		# connects refused: a thread that ran it would not end.
		made = Quickfix::SocketInitiator.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                     settings(Quickfix::SocketInitiator, 'VZS'))
		before = Thread.list
		made.freeze
		assert_raise(FrozenError) { made.start }
		assert((Thread.list - before).all? { |thread| thread.join(5) }, 'the thread start() made has ended')
		assert(made.isStopped)
		assert_nil(made.instance_variable_get(:@quickfixThread))
	ensure
		made&.close
	end

	# Calls the block it was armed with from the next TransportViews.endAt, once, then goes on.
	module HookedEndAt
		class << self
			attr_accessor :hook
		end

		def endAt(addresses)
			hook, HookedEndAt.hook = HookedEndAt.hook, nil
			hook&.call
			super
		end
	end
	Quickfix::TransportViews.singleton_class.prepend(HookedEndAt)

	def test_a_refused_delete_claims_none_this_thread_made_meanwhile
		# The first delete is refused in C++, as block() starts during the call; meanwhile this thread deletes second.
		first = Quickfix::SocketInitiator.new(App.new, Quickfix::MemoryStoreFactory.new,
											  settings(Quickfix::SocketInitiator, 'VRF'))
		second = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
											  settings(Quickfix::SocketAcceptor, 'VRS'))
		blocker = nil
		deleted = nil
		HookedEndAt.hook = lambda do
			blocker = Thread.new { first.block }
			sleep 0.01 until Quickfix._initiatorBlocking(first) || !blocker.alive?
			deleted = Quickfix._destroyTransport(second)
		end
		assert_false(Quickfix._destroyTransport(first))
		assert(deleted, 'the second delete')
		assert(Quickfix._initiatorBlocking(first), 'block() ran')
		view = Quickfix::Session.lookupSession(sessionID('VRF'))
		assert(owner(view).equal?(first))
	ensure
		HookedEndAt.hook = nil
		first.stop if first && !Quickfix._released(first)
		blocker&.join(30)
		Quickfix._destroyTransport(first) if first && !Quickfix._released(first)
	end

	# Raises once, armed, as Thread.new returns the thread it made, where an interrupt can arrive.
	module RaisingThreadNew
		class Raised < StandardError; end

		class << self
			attr_accessor :armed, :made
		end

		def new(...)
			thread = super(...)
			return thread unless RaisingThreadNew.armed
			RaisingThreadNew.armed = false
			RaisingThreadNew.made = thread
			raise Raised
		end
	end
	Thread.singleton_class.prepend(RaisingThreadNew)

	def test_a_start_that_raises_as_its_thread_is_made_leaves_no_thread
		# An initiator's block() runs until stopped, its connects refused: a thread that ran it would not end.
		made = Quickfix::SocketInitiator.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                     settings(Quickfix::SocketInitiator, 'VSTN'))
		RaisingThreadNew.armed = true
		assert_raise(RaisingThreadNew::Raised) { made.start }
		assert_not_nil(RaisingThreadNew.made)
		assert(RaisingThreadNew.made.join(5), 'the thread start() made has ended')
		assert(made.isStopped)
		assert_nil(made.instance_variable_get(:@quickfixThread))
	ensure
		RaisingThreadNew.armed = false
		RaisingThreadNew.made = nil
		made&.close
	end

	def test_a_script_log_is_reached_through_a_view
		# The engine's Log for a Ruby one is an adapter, which the transport frees: getLog's view of it ends, and the
		# script's own Log is untouched.
		factory = CountingLogFactory.new
		made = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                    settings(Quickfix::SocketAcceptor, 'VLOG'), factory)
		log = made.getLog
		log.onEvent('through the view')
		assert(factory.logs.any? { |created| created.events.include?('through the view') })
		assert(owner(log).equal?(made))
		assert(Quickfix._destroyTransport(made))
		assert_ended(log)
		factory.logs.each { |created| created.onEvent('after') }
	end

	def test_session_settings_are_a_copy
		made = Quickfix::SocketInitiator.new(App.new, Quickfix::MemoryStoreFactory.new,
		                                     settings(Quickfix::SocketInitiator, 'VSET'))
		dictionary = made.getSessionSettings(sessionID('VSET'))
		assert_nil(made.getSessionSettings(sessionID('VNONE')))
		assert(Quickfix._destroyTransport(made))
		assert_equal('VSET', dictionary.getString('SenderCompID'))
	end

	def test_what_a_transport_was_made_with_is_returned_itself
		TRANSPORTS.each do |transport|
			app = App.new
			store = Quickfix::MemoryStoreFactory.new
			made = transport.new(app, store, settings(transport, "VW#{short(transport)}"))
			assert(made.getApplication.equal?(app), transport.to_s)
			assert(made.getMessageStoreFactory.equal?(store), transport.to_s)
			assert(Quickfix._destroyTransport(made), transport.to_s)
		end
	end

	def test_what_a_session_holds_of_its_transport_is_not_wrapped
		# Each returned an opaque view of the session's state, freed with the transport.
		[:getStore, :getLog, :getDataDictionaryProvider, :getLogonTime, :getAllowedRemoteAddresses].each do |name|
			assert(!Quickfix::Session.method_defined?(name), name.to_s)
		end
	end
end
