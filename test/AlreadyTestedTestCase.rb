require 'json'
require 'open3'
require 'test/unit'
require 'tmpdir'

# When a push to master runs nothing, because a pull request's run has tested
# the same files (alreadytested.py).
class AlreadyTestedTestCase < Test::Unit::TestCase
  PULL = 'commits/merge/pulls'
  FILES = 'git/commits/merge'
  COMPARED = 'compare/before...head'
  RUNS = 'actions/workflows/build.yml/runs?event=pull_request&head_sha=head'

  # What GitHub says after the merge of a pull request whose run has tested
  # everything, by the path it is asked for.
  def answers
    { PULL => [{ 'number' => 7, 'merged_at' => '2026-12-31T08:00:00Z', 'merge_commit_sha' => 'merge',
                 'head' => { 'sha' => 'head', 'repo' => { 'full_name' => 'owner/repository' } } }],
      FILES => { 'tree' => { 'sha' => 'files' } },
      'git/commits/head' => { 'tree' => { 'sha' => 'files' } },
      COMPARED => { 'behind_by' => 0 },
      RUNS => { 'workflow_runs' => [{ 'id' => 42, 'conclusion' => 'success', 'html_url' => 'https://run/42' }] } }
  end

  # A stand-in for gh: it answers from a file named after the path, and the
  # first questions for the pull request with an empty list if it is late.
  GH = <<~'SH'
    #!/bin/sh
    path=${2#repos/owner/repository/}
    echo "$path" >> "$ANSWERS/asked"
    if [ "$path" = commits/merge/pulls ] && [ "$(wc -l < "$ANSWERS/asked")" -le "$LATE" ]; then echo '[]'; exit; fi
    cat "$ANSWERS/$(echo "$path" | tr / _)"
  SH

  # Asks about the commit "merge", and returns the run it names, if any, and
  # what it printed.
  def asked(answers, late: 0, gh: GH)
    Dir.mktmpdir do |dir|
      answers.each do |path, answer|
        File.write("#{dir}/#{path.tr('/', '_')}", answer.is_a?(String) ? answer : answer.to_json)
      end
      python = ENV['PATH'].split(':').map { |folder| "#{folder}/python3" }.find { |file| File.executable?(file) }
      File.write("#{dir}/gh", gh, perm: 0o755) if gh
      env = { 'PATH' => gh ? "#{dir}:#{ENV['PATH']}" : dir, 'ANSWERS' => dir, 'LATE' => late.to_s, 'WAITS' => '0 0 0',
              'GITHUB_REPOSITORY' => 'owner/repository', 'GITHUB_SHA' => 'merge', 'BEFORE' => 'before',
              'GITHUB_WORKFLOW_REF' => 'owner/repository/.github/workflows/build.yml@refs/heads/master',
              'GITHUB_OUTPUT' => "#{dir}/output", 'GITHUB_STEP_SUMMARY' => "#{dir}/summary" }
      printed, status = Open3.capture2e(env, python, "#{__dir__}/alreadytested.py")
      assert(status.success?, printed)
      [File.exist?("#{dir}/output") ? File.read("#{dir}/output") : nil, printed]
    end
  end

  def assertEverythingRuns(why, answers, **how)
    run, printed = asked(answers, **how)
    assert_nil(run, printed)
    assert(printed.start_with?('Everything runs: ') && printed.include?(why), printed)
  end

  def test_the_run_that_tested_the_files_is_named
    run, printed = asked(answers)
    assert_equal("run=42\n", run, printed)
    assert(printed.include?('pull request #7') && printed.include?('https://run/42'), printed)
  end

  def test_a_pull_request_that_is_linked_late_is_found
    run, printed = asked(answers, late: 2)
    assert_equal("run=42\n", run, printed)
  end

  def test_a_commit_that_no_pull_request_brought
    pull = answers[PULL][0]
    [[], [pull.merge('merge_commit_sha' => 'another')], [pull.merge('merged_at' => nil)]].each do |pulls|
      assertEverythingRuns('not the merge of a pull request', answers.merge(PULL => pulls))
    end
  end

  def test_a_pull_request_from_another_repository
    [{ 'full_name' => 'another/repository' }, nil].each do |repository|
      pull = answers[PULL][0].merge('head' => { 'sha' => 'head', 'repo' => repository })
      assertEverythingRuns('#7 comes from another repository', answers.merge(PULL => [pull]))
    end
  end

  def test_other_files_than_those_tested
    assertEverythingRuns('#7 ended with other files', answers.merge(FILES => { 'tree' => { 'sha' => 'others' } }))
  end

  def test_a_branch_that_lacked_a_part_of_master
    assertEverythingRuns('#7 lacked something', answers.merge(COMPARED => { 'behind_by' => 1 }))
  end

  def test_a_run_that_did_not_pass
    passed = answers[RUNS]['workflow_runs'][0]
    [[], [passed.merge('conclusion' => 'failure')], [passed.merge('conclusion' => nil)],
     [passed, passed.merge('conclusion' => 'failure')]].each do |runs|
      assertEverythingRuns('#7 ended without a run that passed', answers.merge(RUNS => { 'workflow_runs' => runs }))
    end
  end

  def test_no_answer_that_can_be_read
    answers.each_key { |path| assertEverythingRuns("GitHub does not answer about #{path}", answers.except(path)) }
    answers.each_key { |path| assertEverythingRuns('JSONDecodeError', answers.merge(path => '<html>')) }
    answers.each_key { |path| assertEverythingRuns('Error', answers.merge(path => { 'message' => 'Moved' })) }
    assertEverythingRuns('FileNotFoundError', answers, gh: nil)
  end
end
