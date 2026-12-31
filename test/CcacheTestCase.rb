require 'open3'
require 'test/unit'
require 'tmpdir'

# Which of CI's runs may add to the compiler cache (ccache.sh).
class CcacheTestCase < Test::Unit::TestCase
  # What ccache.sh sets beyond the usual for a run of this event. A stand-in
  # takes ccache's place, so that a machine without one runs the test too.
  def rule(event, from = nil)
    Dir.mktmpdir do |dir|
      File.write("#{dir}/ccache", "#!/bin/sh\n", perm: 0o755)
      env = { 'PATH' => "#{dir}:#{ENV['PATH']}", 'CXX' => 'g++', 'RUNNER_TEMP' => dir, 'GITHUB_WORKSPACE' => dir,
              'GITHUB_REPOSITORY' => 'owner/repository', 'GITHUB_EVENT_NAME' => event, 'PULL_REQUEST_FROM' => from }
      output, status = Open3.capture2e(env, "#{__dir__}/ccache.sh", 'env')
      assert(status.success?, output)
      assert(output.include?("CMAKE_CXX_COMPILER_LAUNCHER=#{dir}/ccache\n"), output)
      output.lines(chomp: true).grep(/READONLY|RECACHE/)
    end
  end

  def test_a_push_and_our_own_pull_request_add_to_the_cache
    assert_equal([], rule('push'))
    assert_equal([], rule('pull_request', 'owner/repository'))
  end

  def test_a_pull_request_from_another_repository_only_reads_it
    assert_equal(['CCACHE_READONLY=1'], rule('pull_request', 'another/repository'))
    assert_equal(['CCACHE_READONLY=1'], rule('pull_request', ''))
    assert_equal(['CCACHE_READONLY=1'], rule('pull_request'))
  end

  def test_a_run_started_by_hand_compiles_everything_again
    assert_equal(['CCACHE_RECACHE=1'], rule('workflow_dispatch'))
  end
end
