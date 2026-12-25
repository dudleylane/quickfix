require 'set'
require 'test/unit'
require_relative 'TestPorts'

# The helper the tests draw their ports from (#309). The core runs on a scripted probe and a set of its own, so what
# earlier tests drew through free_port cannot change what these tests see.
class TestPortsTestCase < Test::Unit::TestCase
	def test_a_port_the_probe_repeats_is_drawn_again
		# As two back-to-back bind(0) probes sometimes answer: the same port twice in a row.
		answers = [40001, 40001, 40003]
		handed_out = Set.new
		assert_equal(40001, TestPorts.free_port_from(handed_out) { answers.shift })
		assert_equal(40003, TestPorts.free_port_from(handed_out) { answers.shift })
		assert_equal([], answers)
	end

	def test_a_port_handed_out_earlier_is_not_handed_out_again
		answers = [40005, 40007, 40005, 40009]
		handed_out = Set.new
		assert_equal(40005, TestPorts.free_port_from(handed_out) { answers.shift })
		assert_equal(40007, TestPorts.free_port_from(handed_out) { answers.shift })
		assert_equal(40009, TestPorts.free_port_from(handed_out) { answers.shift })
		assert_equal([], answers)
	end

	def test_a_probe_that_only_repeats_is_an_error
		assert_raise(RuntimeError) { TestPorts.free_port_from(Set[40011]) { 40011 } }
	end

	def test_free_ports_are_all_different
		# The system chooses among thousands of ports: 1,000 draws that forgot the earlier ones would repeat dozens.
		assert_equal(1000, TestPorts.free_ports(1000).uniq.size)
	end
end
