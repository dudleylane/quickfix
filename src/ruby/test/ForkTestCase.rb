require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'
require_relative 'TestPorts'

# A process made with fork has a copy of the binding's state, but of the threads that state tells of only the one that
# forked. The copy counted the binding's spawner as running, so in a process forked from a program that had made a
# transport, a threaded transport waited for it for ever at its first callback (#338), and so did the process at its
# exit (#336). It begins afresh there instead. And its copies of the program's transports share their connections and
# their listener: the exit hook stopped and deleted them, which shut those down for the program too (#337). They are
# left alone, unless the new process is the one that runs them. Each case runs ForkChild.rb, which describes the modes,
# in a process of its own.
class ForkTestCase < Test::Unit::TestCase

	def test_a_forked_process_ends_once_a_transport_was_made
		runChild('made')
	end

	def test_a_forked_process_runs_a_threaded_transport_of_its_own
		checkRun('own')
	end

	def test_a_forked_process_runs_a_threaded_transport_made_before_the_fork
		checkRun('takeover')
	end

	# A polled transport has no thread, so it runs on in whichever process polls it.
	def test_a_forked_process_goes_on_polling_a_transport
		checkRun('handover')
	end

	# The callback runs on a Ruby thread while an engine thread waits for it, and that one is not in the new process.
	def test_a_process_forked_in_a_callback_calls_the_engine
		output = runChild('incallback')
		assert_match(/^sessions=1$/, output)
		assert_match(/^loggedOut=true$/, output)
	end

	def test_a_forked_process_ends_while_the_program_runs_reactors
		assert_match(/^refused=2$/, checkUntouched('reactor'))
	end

	def test_a_forked_process_ends_while_the_program_runs_threaded_transports
		checkUntouched('threaded')
	end

	def test_a_forked_process_ends_while_the_program_polls
		checkUntouched('poll')
	end

	def test_a_forked_process_collects_its_copies
		assert_match(/^copiesLeft=0$/, checkUntouched('collect')) # or the collection has shown nothing
	end

	def test_a_forked_process_stops_and_closes_its_copies
		checkUntouched('close')
	end

	def checkRun(mode)
		output = runChild(mode)
		assert_match(/^loggedOn=true$/, output)
		assert_match(/^onLogon=true$/, output) # the callbacks ran, too, and were not skipped
		assert_match(/^loggedOut=true$/, output)
	end

	# The program's sessions are still logged on and carry a message, and its port still takes a connection.
	def checkUntouched(mode)
		output = runChild(mode)
		assert_match(/^loggedOn=true$/, output)
		assert_no_match(/^forkedLogout/, output)
		assert_match(/^delivered=true$/, output)
		assert_match(/^logouts=0$/, output)
		assert_match(/^listening=true$/, output)
		output
	end

	# Runs ForkChild.rb in a Ruby of its own, killed after 90 seconds. It and the process it forks have to end with 0,
	# and the forked one within 8 seconds. Returns the output.
	def runChild(mode)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, File.join(__dir__, 'ForkChild.rb'), mode,
			TestPorts.free_port.to_s, out: writer, err: writer, pgroup: true)
		writer.close
		status = nil
		900.times do
			break if (status = Process.wait2(pid, Process::WNOHANG))
			sleep 0.1
		end
		begin
			Process.kill('-KILL', pid) # its group: a forked process it has left would hold the pipe open
		rescue Errno::ESRCH
		end
		status ||= Process.wait2(pid)
		output = reader.read
		reader.close
		assert(status[1].success?, "exit status #{status[1].inspect}\n#{output}")
		assert_match(/^forked=0$/, output)
		assert_match(/^quickly=true$/, output)
		assert_match(/^end=true$/, output)
		output
	end
end
