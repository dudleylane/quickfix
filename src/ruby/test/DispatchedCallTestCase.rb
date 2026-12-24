require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A threaded transport's callback runs on a "quickfix callbacks" thread while the connection thread that made it
# waits, holding the engine's locks: a SynchronizedApplication's around its callbacks, and the session's around a
# Log's. An engine call the callback makes runs on that waiting thread, which can take them again, as in C++; made
# on the callbacks thread it waited for them, and the process hung (#266). Each child runs in a process of its own,
# and one that hangs is killed, as before #266 each mode did whose callbacks call the engine under one of those locks.
#
# When the call is on another session, the locks can be the ones that session's own connection thread holds while it
# waits for a callback of its own. With one callbacks thread for every connection, that callback waited for the one
# making the call, which waited for the locks: the process hung for good, under two counterparties' ordinary traffic
# or a peer's refused Logons (GHSA-pf7j-4cr3-mqpg). With a callbacks thread for each connection it returns, and the
# locks with it.
class DispatchedCallTestCase < Test::Unit::TestCase
	# fromApp replies through the SynchronizedApplication whose mutex the connection thread holds.
	def test_a_callback_replies_through_a_synchronized_application
		lines, status, output = runChild('reply')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['replied'], output)
		assert_equal('re-R1', lines['received'], output)
		assert_ended(lines, status, output)
	end

	# A Log's onIncoming, called holding the session's lock, replies on the same session.
	def test_a_log_callback_replies_on_its_own_session
		lines, status, output = runChild('log')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['replied'], output)
		assert_equal('re-L1', lines['received'], output)
		assert_ended(lines, status, output)
	end

	# fromApp sends to another session while that session's connection thread holds its lock, for its Log's onIncoming.
	def test_a_callback_sends_on_a_session_whose_log_callback_is_running
		assert_forwarded('crosslog')
	end

	# The same while the other session's connection thread holds the mutex of a SynchronizedApplication of its own, for
	# its fromApp.
	def test_a_callback_sends_on_a_session_whose_application_callback_is_running
		assert_forwarded('crosswrapper')
	end

	# The reply's toApp and onOutgoing run as callbacks of the handed call, and the onOutgoing, called holding the
	# session's lock, reads the session's sequence number under it.
	def test_a_callback_of_a_handed_call_makes_a_call_of_its_own
		lines, status, output = runChild('nested')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('re-N1', lines['toapp'], output)
		assert_match(/\A[1-9][0-9]*\z/, lines['outgoing_seq'].to_s, output)
		assert_equal('true', lines['replied'], output)
		assert_equal('re-N1', lines['received'], output)
		assert_ended(lines, status, output)
	end

	# A DoNotSend from the reply's toApp drops it, and a SessionNotFound from the handed call reaches the callback.
	def test_exceptions_cross_back_to_where_they_are_expected
		lines, status, output = runChild('exceptions')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('false', lines['x1_replied'], output)
		assert_equal('true', lines['x2_replied'], output)
		assert_equal('SessionNotFound', lines['x3_rescued'], output)
		assert_equal('re-X2', lines['received'], output)
		assert_ended(lines, status, output)
	end

	# A skipped reply (#228) is tried again and sent once; with a raise pending, it is never sent.
	def test_a_skipped_reply_is_sent_once_or_not_at_all
		lines, status, output = runChild('skips')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['s1_replied'], output)
		assert_equal('MyError', lines['s2_raised'], output)
		assert_equal('re-S1', lines['received'], output)
		assert_ended(lines, status, output)
	end

	# A transport made inside a callback with the same wrapper calls its session's onCreate through it, back on the
	# callbacks thread, which is handed the session it is making.
	def test_a_transport_is_made_inside_a_callback_with_the_same_wrapper
		lines, status, output = runChild('construct')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['oncreate_kept'], output)
		assert_equal('true', lines['constructed'], output)
		assert_equal('1', lines['oncreate'], output)
		assert_equal('[0, 0, 0]', lines['constructions'], output)
		assert_ended(lines, status, output)
	end

	# A Thread#kill landing in a callback of a handed call (#147): the call completes, no further callback runs on
	# the connection's callbacks thread, and the kill ends it once the callback that made the call has returned.
	def test_a_kill_landing_in_a_callback_of_a_handed_call_ends_the_callbacks_thread
		lines, status, output = runChild('kill')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['in_callback'], output)
		assert_equal('true', lines['killed'], output)
		assert_equal('false', lines['status'], output)
		assert_equal('0', lines['outgoing'], output)
		assert_equal('re-K1', lines['received'], output)
		assert_not_match(/lost before it could be delivered/, output)
		assert_ended(lines, status, output)
	end

	# The spawner, running a connection's first callback because it could not make the connection a thread of its own,
	# ends while another connection's first callback waits for it: the waiting callback is skipped, and its connection
	# thread released, so the acceptor stops. Each waiting thread is woken on its own (#266).
	def test_a_callback_waiting_for_the_spawner_when_it_ends_is_skipped
		lines, status, output = runChild('killqueued')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['in_callback'], output)
		assert_equal('true', lines['on_spawner'], output)
		assert_equal('true', lines['killed'], output)
		assert_equal('INI2', lines['ran'], output)
		assert_not_match(/lost before it could be delivered/, output)
		assert_ended(lines, status, output)
	end

	def assert_forwarded(mode)
		lines, status, output = runChild(mode)
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['second_logged_on'], output)
		assert_equal('true', lines['forwarding'], output)
		assert_equal('true', lines['held'], output)
		assert_equal('true', lines['forwarded'], output)
		assert_equal('re-F1', lines['received'], output)
		assert_ended(lines, status, output)
	end

	def assert_ended(lines, status, output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'DispatchedCallChild.rb')
			reader, writer = IO.pipe
			pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, dir, mode, out: writer, err: writer)
			writer.close
			status = nil
			600.times do
				break if (status = Process.wait2(pid, Process::WNOHANG))
				sleep 0.1
			end
			unless status
				Process.kill('KILL', pid)
				status = Process.wait2(pid)
			end
			output = reader.read
			reader.close
			lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
			[lines, status[1], output]
		end
	end
end
