require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# The engine holds each Log a LogFactory creates until destroy; the binding keeps the script's Log alive meanwhile
# and hands destroy the object create returned (#205). Each case runs in a process of its own, so that a crash is a
# failure here.
class ScriptLogFactoryTestCase < Test::Unit::TestCase

	# A factory that keeps nothing: after GC, a message still reaches its log because the binding keeps it.
	def test_a_factory_that_keeps_nothing
		lines = child('drop')
		assert_equal('true', lines['loggedOn'], lines.inspect)
		assert_equal('true', lines['logged_after_gc'], lines.inspect)
	end

	# destroy is handed the object create returned (the script's own dict empties), and the binding releases its own
	# hold on it (its keep map empties).
	def test_destroy_gets_the_created_log
		lines = child('match')
		assert_equal('0', lines['held_after_destroy'], lines.inspect)
		assert_equal('0', lines['binding_held'], lines.inspect)
	end

	# One Log returned for every create: kept once per address with a count, released only after the last destroy.
	def test_a_shared_log
		lines = child('shared')
		assert_equal('0', lines['outstanding'], lines.inspect)
		assert_equal('0', lines['binding_held'], lines.inspect)
	end

	# A factory frozen before the transport is made: the binding writes nothing to it (#275), so the transport is made
	# and closed, and this thread's callback count is not left stuck.
	def test_a_frozen_factory
		lines = child('frozen_factory')
		assert_equal('ok', lines['made'], lines.inspect)
		assert_equal('false', lines['in_callback'], lines.inspect)
		assert_equal('2', lines['binding_held'], lines.inspect)
		assert_equal('ok', lines['closed'], lines.inspect)
		assert_equal('0', lines['binding_held_after_close'], lines.inspect)
	end

	# Everything reachable from the factory frozen once the transport is made, its one Log counted for the transport and
	# its session: close's delete releases both and finishes.
	def test_everything_the_factory_holds_frozen
		lines = child('frozen_reachable')
		assert_equal('1', lines['binding_held'], lines.inspect)
		assert_equal('ok', lines['closed'], lines.inspect)
		assert_equal('false', lines['in_callback'], lines.inspect)
		assert_equal('0', lines['binding_held_after_close'], lines.inspect)
	end

	# The same, deleted by the GC: its free finishes, and GC.start raises nothing.
	def test_everything_the_factory_holds_frozen_then_collected
		lines = child('frozen_collected')
		assert_equal('ok', lines['collected'], lines.inspect)
		assert_equal('false', lines['registered'], lines.inspect)
		assert_equal('false', lines['in_callback'], lines.inspect)
		assert_equal('0', lines['binding_held_after_collect'], lines.inspect)
	end

	private

	def child(mode)
		Dir.mktmpdir { |dir| run_in(dir, mode) }
	end

	def run_in(dir, mode)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby,
			File.join(__dir__, 'ScriptLogFactoryChild.rb'), dir, mode, out: writer, err: writer)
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
		assert(status[1].success?, "exit status #{status[1].inspect}\n#{output}")
		assert_no_match(/Sanitizer/, output)
		lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
		assert_equal('true', lines['survived'], output)
		lines
	end
end
