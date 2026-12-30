require 'rbconfig'
require 'socket'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A callback that the binding cannot run must not count as one that returned (#323): the program has ended the Ruby
# thread it would run on, or its transport's own thread is being ended. The application has a say in a Logon and in an
# application message, so one whose callback was skipped is neither taken nor sent, and the session disconnects. Each
# case runs in a process of its own (SkippedCallbackChild.rb), and one that hangs is killed.
class SkippedCallbackTestCase < Test::Unit::TestCase
	# Without the spawner, a new connection's callbacks have no thread: its Logon is refused, however often it is sent,
	# and stderr says so once. A session already on goes on. A transport made later starts another spawner, which serves
	# the first transport as well, and so does one that is run.
	def test_a_logon_is_refused_when_fromadmin_cannot_be_called
		lines, status, output, errors = runChild('spawner')
		assert_equal('false,false,false', lines['second_logged_on'], output)
		assert_equal('', lines['second_asked'], output)
		assert_equal('S1', lines['received'], output)
		assert_equal('true', lines['third_logged_on'], output)
		assert_equal('true', lines['second_logged_on_later'], output)
		assert_equal('INI2', lines['second_asked_later'], output)
		assert_equal('true', lines['spawner_after_a_poll'], output)
		assert_said_once('fromAdmin', errors, output)
		assert_ended(lines, status, output)
	end

	# An order that arrives once the connection's callbacks thread has ended is not counted. The session disconnects,
	# and the order is sent again on the next connection, which has a thread of its own.
	def test_an_order_arrives_later_when_fromapp_cannot_be_called
		lines, status, output, errors = runChild('worker')
		assert_equal('W1 again', lines['received'], output)
		assert_said_once('fromApp', errors, output)
		assert_ended(lines, status, output)
	end

	# toApp can refuse to send an old order again, so one is not sent again without it. The session disconnects, and the
	# next connection, which has a thread of its own, asks toApp and sends the order.
	def test_an_order_is_not_sent_again_when_toapp_cannot_be_called
		lines, status, output, errors = runChild('resend')
		assert_equal('O1,O1 again', lines['received'], output)
		assert_equal('O1,O1 again', lines['offered'], output)
		assert_said_once('toApp', errors, output)
		assert_ended(lines, status, output)
	end

	# toAdmin can add a password to a Logon, so none is sent without it.
	def test_a_logon_is_not_sent_when_toadmin_cannot_be_called
		lines, status, output, errors = runChild('logon')
		assert_equal('secret', lines['logons'], output)
		assert_said_once('toAdmin', errors, output)
		assert_ended(lines, status, output)
	end

	# A kill that lands in toAdmin for the answer to a Logon ends the thread that onLogon would run on. A callback a kill
	# lands in counts as finished (#147), so the answer is sent. But the application is not told of the session, so it is
	# not on: it disconnects at once, and logs on with a thread of its own on the next connection.
	def test_a_session_is_not_on_when_onlogon_cannot_be_called
		lines, status, output, errors = runChild('answering')
		assert_equal('1', lines['told'], output)
		assert_equal('2', lines['logons'], output)
		assert_said_once('onLogon', errors, output)
		assert_ended(lines, status, output)
	end

	# A kill lands in one order's fromApp, on a reactor's own thread, with the next order read already. The next one's
	# fromApp is not called on a thread that is being ended, so that order is not counted, and arrives after a restart.
	# A Logout is still answered without the application.
	def test_an_order_read_while_the_transport_is_stopped_arrives_after_a_restart
		lines, status, output = runChild('stopping')
		assert_equal('P0,P1', lines['received'], output)
		assert_equal('P2 again', lines['received_later'], output)
		assert_equal('true', lines['logout_answered'], output)
		assert_ended(lines, status, output)
	end

	# In one write, so that no other thread's output can stand in the middle of the line. It was torn after 128 bytes.
	def assert_said_once(callback, errors, output)
		line = /\Aquickfix: #{callback} was not called: .*, so the session is disconnected\n\z/
		assert_equal(1, errors.grep(line).size, output)
	end

	def assert_ended(lines, status, output)
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# The child's stderr is a socket that keeps what each write() sent apart: errors has one text for each.
	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'SkippedCallbackChild.rb')
			reader, writer = IO.pipe
			error_reader, error_writer = UNIXSocket.pair(:SEQPACKET)
			pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, dir, mode, out: writer, err: error_writer)
			writer.close
			error_writer.close
			reading = Thread.new do
				errors = []
				while (text = error_reader.recv(65536)) && !text.empty?
					errors << text
				end
				errors
			end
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
			errors = reading.value
			error_reader.close
			lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
			[lines, status[1], output + "stderr, each write by itself:\n" + errors.map(&:inspect).join("\n"), errors]
		end
	end
end
