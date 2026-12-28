require 'open3'
require 'test/unit'
require 'tmpdir'

# The rule by which ptcompare.py judges the four runs of pt that ptgate.sh makes.
class PtCompareTestCase < Test::Unit::TestCase
  NAME = 'Deserializing Heartbeat messages'

  # Judges four runs of one benchmark -- base, head, base, head --, each given
  # by its time in us, its cost in cycles and the CPUs that other programs kept
  # busy, or nil for what pt did not print. Returns what ptcompare.py printed
  # and whether it was content.
  def judge(*runs)
    Dir.mktmpdir do |dir|
      files = runs.each_with_index.map do |(time, cycles, others), i|
        "#{dir}/#{i}.txt".tap do |file|
          File.write(file, <<~EOS)
            TSC 2.712 cycles/ns, sampling overhead 10.324 ns (subtracted); latency shown for operations above 100.000 ns
            #{NAME}
                n=100000 reps=5  median #{time} us  min 0.9  max 1.2  sd 0.01  cv 1.1%#{measured(cycles, others)}
          EOS
        end
      end
      output, status = Open3.capture2e('python3', "#{__dir__}/ptcompare.py", *files)
      [output, status.success?]
    end
  end

  def measured(cycles, others) = "#{"  cycles #{cycles}" if cycles}#{"  others #{others}" if others}"

  # The same work in 15% more time, as with other cores busy (#318).
  def test_slowerClock
    output, content = judge([1.0, 3590], [1.15, 3600], [1.0, 3590], [1.15, 3600])
    assert(content, output)
  end

  # 15% more work in the same time, as with other cores busy during the base's
  # runs only (#318).
  def test_slowerCodeOnAFasterClock
    output, content = judge([1.15, 3590], [1.15, 4130], [1.15, 3590], [1.15, 4130])
    assert(!content, output)
    assert_match(/^#{NAME} .*  cycles  REGRESSION$/, output)
  end

  # The base's pt is from before it counted cycles, or several threads share the
  # benchmark's work, or the kernel gives no counters.
  def test_byTimeUnlessEveryRunHasCycles
    output, content = judge([1.0, nil], [1.15, 3600], [1.0, 3590], [1.15, 3600])
    assert(!content, output)
    assert_match(/^#{NAME} .*  time  REGRESSION$/, output)
  end

  # A benchmark of whole sessions, on a quiet machine.
  def test_slowerSessions
    output, content = judge([33.0, nil, 0.2], [38.0, nil, 0.2], [33.0, nil, 0.2], [38.0, nil, 0.2])
    assert(!content, output)
    assert_match(/^FAILED: /, output)
  end

  # Other programs ran during the head's runs, or the base's, where they hide a
  # slower build, or during one run, and the other pair is slower too.
  def test_sessionsBesideOtherPrograms
    quiet, busy, slower = [33.0, nil, 0.2], [40.0, nil, 3.1], [40.0, nil, 0.2]
    [[quiet, busy, quiet, busy], [busy, slower, busy, slower], [quiet, slower, quiet, busy]].each do |runs|
      output, content = judge(*runs)
      assert(!content, output)
      assert_match(/^#{NAME} .*  not judged: other programs ran$/, output)
      assert_match(/^INCONCLUSIVE: 1 /, output)
    end
  end

  def test_oneQuietPairClearsSessions
    output, content = judge([33.0, nil, 0.2], [40.0, nil, 3.1], [33.0, nil, 0.2], [33.5, nil, 0.2])
    assert(content, output)
  end

  def test_slowerInOnePairOnly
    output, content = judge([1.0, 3590], [1.15, 4130], [1.0, 3590], [1.0, 3590])
    assert(content, output)
  end

  def test_tooFastToFail
    output, content = judge([0.1, 359], [0.115, 413], [0.1, 359], [0.115, 413])
    assert(content, output)
  end

  def test_tooNoisyToJudge
    output, content = judge([1.0, 3590], [1.5, 5385], [1.0, 3590], [1.0, 3590])
    assert(!content, output)
    assert_match(/^INCONCLUSIVE: /, output)
  end
end
