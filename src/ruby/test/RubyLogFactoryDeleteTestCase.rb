require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# Since #205 a script LogFactory's Log is kept and handed back to destroy by identity, but the C++ director behind it
# was never deleted -- it leaked after destroy (#213). The fix gives the Log's Ruby object back the ownership create
# disowned, on the release that drops the keep, so collecting it deletes the director. The measure is in-use bytes
# (mallinfo2, through Fiddle) per transport cycle. A script LogFactory carries an unexplained per-cycle baseline, the
# same across its modes, so each mode is compared against the delegating control, whose Log is a C++ one the inner
# factory frees -- no director to leak. Unfixed, distinct leaks three directors (~98 B each) and renewed-shared one
# per cycle above the control; fixed, both sit on it (a few bytes). Each case runs in a process of its own, so a crash
# is a failure here; the ASan leg runs these too (mallinfo2 cannot see its allocator, so the bytes comparison bites
# only on the plain leg, but a use-after-free or double free aborts the run).
class RubyLogFactoryDeleteTestCase < Test::Unit::TestCase

	# A mode that deletes its directors sits within MARGIN of the control; a lost re-own leaves one director per cycle
	# (~98 B) above it, well clear of the fixed diffs (a few bytes, repeatable to under 1 B).
	MARGIN = 40.0

	# The control: a factory forwarding to an inner C++ ScreenLogFactory, whose Log it never owns -- the per-cycle
	# baseline with no director to delete (and, under ASan, no double free).
	def baseline
		@@baseline ||= child('heap_delegating')['per_cycle'].to_f
	end

	# A new Log per create -> every destroy drops its keep, so the fix re-owns each and its collection deletes the
	# director. Unfixed, three directors leak above the control.
	def test_distinct_logs_are_deleted_after_destroy
		distinct = child('heap_distinct')['per_cycle'].to_f
		assert_operator(distinct - baseline, :<, MARGIN,
			"distinct #{distinct} vs control #{baseline} B/cycle: a new Log per create is not deleted after destroy")
	end

	# One Log per transport, renewed between cycles so it is collectable -> released and re-owned only after the last
	# destroy, the single director deleted once. Unfixed, one director leaks per cycle above the control.
	def test_a_shared_log_is_deleted_after_its_last_destroy
		shared = child('heap_shared')['per_cycle'].to_f
		assert_operator(shared - baseline, :<, MARGIN,
			"shared #{shared} vs control #{baseline} B/cycle: a shared Log is not deleted after its last destroy")
	end

	private

	def child(mode)
		Dir.mktmpdir { |dir| run_in(dir, mode) }
	end

	def run_in(dir, mode)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby,
			File.join(__dir__, 'RubyLogFactoryDeleteChild.rb'), dir, mode, out: writer, err: writer)
		writer.close
		status = nil
		1800.times do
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
