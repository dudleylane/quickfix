require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'

# Thread.handle_interrupt defers Thread#raise, Thread#kill and a signal with no trap, but not a trap proc, which Ruby
# runs on the main thread at the next check point whatever the mask, and in Ruby 3.3 every C method's return is one.
# A trap proc that raises or exits there cut the binding's bookkeeping short after a delete or a constructor: views
# left live over freed sessions, a transport freed under the views onCreate took, a construction counted for good,
# marks never ended (GHSA-pj86-5g8j-376h). The binding runs each such block again until it ends
# (Quickfix._uninterrupted) and raises the trap's exception after. Each case runs in a process of its own, which
# signals itself at one step (SignalTrapChild.rb).
class SignalTrapTestCase < Test::Unit::TestCase
	KINDS = { 'raise' => 'Interrupt', 'exit' => 'SystemExit' }.freeze

	# The views a delete's own callbacks took on its thread are ended with the rest, and the owners let go.
	def test_a_trap_after_a_delete_leaves_no_view_of_what_it_freed
		KINDS.each do |kind, raised|
			lines = runSite('claim', kind, raised)
			assert_equal('true released=true', lines['seen'], kind)
			assert_equal('false false', lines['viewLiveSessionLive'], kind)
			assert_equal('0', lines['owned'], kind)
		end
	end

	# The views onCreate took get their transport, which they then keep from the collector.
	def test_a_trap_after_a_constructor_leaves_its_views_their_transport
		KINDS.each do |kind, raised|
			lines = runSite('constructed', kind, raised)
			assert_equal('2 owned=2', lines['views'], kind)
			assert_equal('true true', lines['viewsLiveSessionsLive'], kind)
			assert_equal('SA,SB', lines['names'], kind)
		end
	end

	def test_a_trap_as_a_construction_starts_leaves_none_counted
		KINDS.each do |kind, raised|
			assert_equal('[0, 0, 0] constructing=0', runSite('started', kind, raised)['constructions'], kind)
		end
	end

	def test_a_trap_as_a_construction_ends_leaves_none_counted
		KINDS.each do |kind, raised|
			assert_equal('[0, 0, 0] constructing=0', runSite('deleted', kind, raised)['constructions'], kind)
		end
	end

	# The delete is not made, and nothing is left marked: another thread still finds the session.
	def test_a_trap_as_a_delete_marks_leaves_nothing_marked
		KINDS.each do |kind, raised|
			lines = runSite('dying', kind, raised)
			assert_equal('false dying=0 elsewhere=view', lines['released'], kind)
			assert_equal('true dyingAfter=0', lines['again'], kind)
		end
	end

	def test_a_trap_after_a_constructor_that_raised_leaves_no_view_of_what_it_freed
		KINDS.each do |kind, raised|
			lines = runSite('dangling', kind, raised)
			assert_equal('1 viewLiveSessionLive=false false', lines['views'], kind)
			assert_equal('[0, 0, 0]', lines['constructions'], kind)
		end
	end

	private

	# The child's lines as key => the rest of the line, after checking it signalled, raised the trap's exception and
	# ended normally.
	def runSite(site, kind, raised)
		status, output = runChild(site, kind)
		label = "#{site} #{kind}: #{output}"
		assert(status.success?, label)
		lines = output.lines.to_h { |line| line.chomp.split('=', 2) }
		assert_equal('true', lines['signalled'], label)
		assert_nil(lines['continued'], label)
		assert_equal(raised, lines['outcome'], label)
		assert_equal('true', lines['done'], label)
		lines
	end

	def runChild(site, kind)
		reader, writer = IO.pipe
		child = File.join(__dir__, 'SignalTrapChild.rb')
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, site, kind, out: writer, err: writer)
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
		[status[1], output]
	end
end
