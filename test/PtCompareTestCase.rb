require 'open3'
require 'test/unit'
require 'tmpdir'

# The rule by which ptcompare.py judges the runs of pt that ptgate.sh makes, in
# pairs of one run of each build.
class PtCompareTestCase < Test::Unit::TestCase
  NAME = 'Deserializing Heartbeat messages'
  VERDICTS = { 0 => :passes, 1 => :fails, 2 => :usage, 3 => :undecided }

  # Judges runs of one benchmark -- base, head, base, head --, each given by its
  # time in us, its cost in cycles and the CPUs that other programs kept busy, or
  # nil for what pt did not print. A run of several benchmarks is a list of those.
  # Returns what ptcompare.py printed and its verdict.
  def judge(*runs)
    Dir.mktmpdir do |dir|
      files = runs.each_with_index.map do |run, i|
        "#{dir}/#{i}.txt".tap do |file|
          File.write(file, "TSC 2.712 cycles/ns, sampling overhead 10.324 ns (subtracted)\n")
          (run[0].is_a?(Array) ? run : [run]).each_with_index do |(time, cycles, others), number|
            File.write(file, <<~EOS, mode: 'a')
              #{NAME}#{" #{number + 1}" if number > 0}
                  n=100000 reps=5  median #{time} us  min 0.9  max 1.2  sd 0.01  cv 1.1%#{measured(cycles, others)}
            EOS
          end
        end
      end
      output, status = Open3.capture2e('python3', "#{__dir__}/ptcompare.py", *files)
      [output, VERDICTS[status.exitstatus]]
    end
  end

  def measured(cycles, others) = "#{"  cycles #{cycles}" if cycles}#{"  others #{others}" if others}"

  # The same work in 15% more time, as with other cores busy (#318).
  def test_slowerClock
    output, verdict = judge([1.0, 3590], [1.15, 3600], [1.0, 3590], [1.15, 3600])
    assert_equal(:passes, verdict, output)
  end

  # 15% more work in the same time, as with other cores busy during the base's
  # runs only (#318).
  def test_slowerCodeOnAFasterClock
    output, verdict = judge([1.15, 3590], [1.15, 4130], [1.15, 3590], [1.15, 4130])
    assert_equal(:fails, verdict, output)
    assert_match(/^#{NAME} .*  cycles  REGRESSION$/, output)
  end

  # The base's pt is from before it counted cycles, or several threads share the
  # benchmark's work, or the kernel gives no counters.
  def test_byTimeUnlessEveryRunHasCycles
    runs = [[1.0, 3590], [1.15, 3600], [1.0, 3590], [1.15, 3600]]
    4.times do |i|
      output, verdict = judge(*runs.each_with_index.map { |(time, cycles), j| [time, (cycles unless i == j)] })
      assert_equal(:fails, verdict, output)
      assert_match(/^#{NAME} .*  time  REGRESSION$/, output)
    end
  end

  # One pair of two shows the head slower, the first or the second: a third pair
  # decides (#406).
  def test_thirdPairDecides
    same, slower = [[1.0, 3590], [1.0, 3590]], [[1.0, 3590], [1.15, 4130]]
    [[same, slower], [slower, same]].each do |two|
      output, verdict = judge(*two.flatten(1))
      assert_equal(:undecided, verdict, output)
      assert_match(/^#{NAME} .*  cycles  undecided$/, output)
      output, verdict = judge(*two.flatten(1), *same)
      assert_equal(:passes, verdict, output)
      output, verdict = judge(*two.flatten(1), *slower)
      assert_equal(:fails, verdict, output)
    end
  end

  # What another benchmark still needs changes nothing for one that regressed.
  def test_regressionBesideAnUndecidedBenchmark
    base = [[1.0, 3590], [1.0, 3590]]
    output, verdict = judge(base, [[1.0, 3590], [1.15, 4130]], base, [[1.15, 4130], [1.15, 4130]])
    assert_equal(:fails, verdict, output)
    assert_match(/^FAILED: 1 /, output)
  end

  # A benchmark of whole sessions, on a quiet machine.
  def test_slowerSessions
    output, verdict = judge([33.0, nil, 0.2], [38.0, nil, 0.2], [33.0, nil, 0.2], [38.0, nil, 0.2])
    assert_equal(:fails, verdict, output)
    assert_match(/^FAILED: /, output)
  end

  # Other programs ran during a pair's run of the head, or of the base, where
  # they hide a slower build: the pair doesn't count, whatever it shows.
  def test_sessionsBesideOtherPrograms
    quiet, busy, slower = [33.0, nil, 0.2], [40.0, nil, 3.1], [40.0, nil, 0.2]
    [[quiet, busy], [busy, slower]].each do |disturbed|
      [disturbed, [quiet, quiet], [quiet, slower]].each do |other|
        output, verdict = judge(*disturbed, *other)
        assert_equal(:undecided, verdict, output)
        assert_match(/^#{NAME} .*  undecided: other programs ran$/, output)
      end
      output, verdict = judge(*disturbed, quiet, quiet, *disturbed, quiet, quiet)
      assert_equal(:passes, verdict, output)
      output, verdict = judge(*disturbed, quiet, slower, *disturbed, quiet, slower)
      assert_equal(:fails, verdict, output)
    end
  end

  def test_tooFastToFail
    [[0.115, 413], [0.1, 359]].each do |last|
      output, verdict = judge([0.1, 359], [0.115, 413], [0.1, 359], last)
      assert_equal(:passes, verdict, output)
    end
  end

  def test_tooNoisyToJudge
    same, slower, far = [[1.0, 3590], [1.0, 3590]], [[1.0, 3590], [1.15, 4130]], [[1.0, 3590], [1.5, 5385]]
    [[far, same], [same, slower, far]].each do |pairs|
      output, verdict = judge(*pairs.flatten(1))
      assert_equal(:fails, verdict, output)
      assert_match(/^INCONCLUSIVE: /, output)
    end
  end

  def test_runsComeInTwoPairsOrMore
    [2, 3, 5].each do |count|
      output, verdict = judge(*[[1.0, 3590]] * count)
      assert_equal(:usage, verdict, output)
    end
  end
end
