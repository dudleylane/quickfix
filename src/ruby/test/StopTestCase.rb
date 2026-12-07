require 'rbconfig'
require 'socket'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A threaded transport's callbacks run on Ruby threads of the binding's while the engine thread that made each waits
# for it (#104), and a stop made from one runs on that engine thread (#266). It returns and stops the transport, its
# own or another (#269), as in C++ and Python; on one of the transport's own threads it cannot join that thread, which
# runs on until a later stop joins it (#255), and the transport stays pinned until then. Only a callback the binding
# runs without a thread of its own, when none can be made, still refuses with ThreadError (#111). Each case runs in a
# process of its own, which a hang cannot take the suite down with.
class StopTestCase < Test::Unit::TestCase

	# Unforced, the stop waits for the session it cannot log out from that thread: 10 s, and on an acceptor up to 5 s
	# more (#260, #261).
	def test_stop_own_threaded_acceptor_from_callback
		assertStoppedOwn('own-acceptor')
	end

	def test_stop_own_threaded_initiator_from_callback
		assertStoppedOwn('own-initiator')
	end

	def test_stop_own_threaded_ssl_acceptor_from_callback
		assertStoppedOwn('own-sslacceptor')
	end

	def test_stop_own_threaded_ssl_initiator_from_callback
		assertStoppedOwn('own-sslinitiator')
	end

	# Another transport's threads are all joined, so its pin goes; the stopping transport runs on.
	def test_stop_another_transport_from_callback
		lines, status, output = runChild('other')
		assert_equal('true', lines['logged_on'], output)
		assert_match(/\Areturned seconds=[\d.]+ stopped=true pinned=false thread=quickfix callbacks\z/, lines['callback'],
			output)
		assert_operator(lines['callback_seconds'].to_f, :<, 30, output)
		assert_equal('true', lines['a_running'], output)
		assert_equal('true', lines['a_pinned'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_stop_from_callback_thread
		lines, status, output = runChild('thread')
		assert_equal('stopped', lines['callback'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Killed while its stop runs, the callback's Ruby thread ends once the stop has returned, the transport stopped and
	# still pinned for the engine thread the stop left, which a later stop joins (#147).
	def test_kill_callback_thread_during_stop
		lines, status, output = runChild('kill')
		assert_equal('true', lines['callback_thread_ended'], output)
		assert_equal('false', lines['callback_thread_status'], output)
		assert_equal('none', lines['callback'], output)
		assert_equal('true', lines['pinned_after_callback'], output)
		assert_operator(lines['second_stop_seconds'].to_f, :<, 5, output)
		assert_equal('false', lines['pinned_after_second_stop'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# The program ends while a callback's stop runs: the at_exit hook's stop waits for it, and for the engine thread
	# it left, and the process exits normally.
	def test_exit_during_stop_from_callback
		lines, status, output = runChild('exit')
		assert_equal('true', lines['exiting'], output)
		assert_match(/\Areturned seconds=[\d.]+ stopped=true pinned=true thread=quickfix callbacks\z/,
			lines['callback_during_exit'], output)
		assert_nil(lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# The spawner runs a callback itself when no thread can be made for it. A stop there would wait for an engine
	# thread that waits for the spawner, here the other connection's, so it raises (#111).
	def test_stop_from_spawner_callback_raises
		lines, status, output = runChild('spawner')
		assert_match(/\Aquickfix spawner: ThreadError: Quickfix::ThreadedSocketAcceptor#stop cannot be called from a callback the binding runs without a thread of its own/,
			lines['callback'], output)
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Left out of the callback, the ThreadError ends the process with status 1, as any exception a callback lets out
	# does (#112).
	def test_stop_from_spawner_callback_unrescued
		lines, status, output = runChild('spawner-unrescued')
		assert_equal(1, status.exitstatus, "exit status #{status.inspect}\n#{output}")
		assert_match(/cannot be called from a callback the binding runs without a thread of its own.*\(ThreadError\)/,
			output)
		assert_nil(lines['callback'], output)
	end

	def assertStoppedOwn(mode)
		lines, status, output = runChild(mode)
		assert_match(/\Areturned seconds=[\d.]+ stopped=true pinned=true thread=quickfix callbacks\z/, lines['callback'],
			output)
		assert_operator(lines['callback_seconds'].to_f, :<, 30, output)
		assert_equal('true', lines['start_thread_ended'], output)
		assert_equal('true', lines['pinned_after_callback'], output)
		assert_operator(lines['second_stop_seconds'].to_f, :<, 5, output)
		assert_equal('false', lines['pinned_after_second_stop'], output)
		assert_equal('true', lines['stopped'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		port = TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'StopChild.rb')
			reader, writer = IO.pipe
			pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, dir, port.to_s, mode,
				out: writer, err: writer)
			writer.close
			status = nil
			900.times do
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
