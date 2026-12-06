require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A threaded transport's engine threads cannot run Ruby, so each one's callbacks run on a Ruby thread of its own,
# which the binding's spawner thread makes at the engine thread's first callback, and which ends once the engine
# thread has ended (#104). Each case runs in a process of its own (CallbackThreadChild.rb), and one that hangs is
# killed.
class CallbackThreadTestCase < Test::Unit::TestCase
	# Eight connections at once: each one's callbacks run on a thread of its own, and each of those threads ends once
	# its connection has, while the acceptor runs on.
	def test_each_connection_has_a_callbacks_thread_that_ends_with_it
		lines, status, output = runChild('connections')
		assert_equal('8', lines['logged_on'], output)
		assert_equal('8', lines['distinct'], output)
		assert_equal('quickfix callbacks', lines['names'], output)
		assert_equal('1', lines['spawners'], output)
		assert_equal('0', lines['left'], output)
		assert_equal('true', lines['all_ended'], output)
		assert_ended(lines, status, output)
	end

	# When the spawner cannot make a connection's first thread, it runs that callback itself rather than skip it, and
	# the connection's next callback gets a thread of its own.
	def test_a_callback_runs_on_the_spawner_when_no_thread_can_be_made
		lines, status, output = runChild('fallback')
		assert_equal('1', lines['logged_on'], output)
		assert_equal('quickfix spawner', lines['fromadmin_thread'], output)
		assert_equal('quickfix callbacks', lines['onlogon_thread'], output)
		assert_ended(lines, status, output)
	end

	def assert_ended(lines, status, output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'CallbackThreadChild.rb')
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
