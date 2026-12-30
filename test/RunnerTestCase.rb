require './Runner'
require 'open3'
require 'test/unit'
require 'tmpdir'
require_relative 'harness_test_helper'

class RunnerTestCase < Test::Unit::TestCase
  # createProcess waits for something to listen on the port before it reads
  # the definition, so give it a listener.
  def setup
    @port = HarnessTest.port
    @listener = TCPServer.open('127.0.0.1', @port)
  end

  def teardown
    @listener.close
  end

  def test_createProcess
    process = createProcess("foo\nbar\niCONNECT\nbaz", "127.0.0.1", @port)
    assert process.kind_of?(ReflectorClient)
    process = createProcess("iCONNECT\nfoo\nbar\nbaz", "127.0.0.1", @port)
    assert process.kind_of?(ReflectorClient)
    process = createProcess("foo\nbar\neCONNECT\nbaz", "127.0.0.1", @port)
    assert process.kind_of?(ReflectorServer)
    process = createProcess("eCONNECT\nfoo\nbar\nbaz", "127.0.0.1", @port)
    assert process.kind_of?(ReflectorServer)
    process = createProcess("foo\nbar\nbaz", "127.0.0.1", @port)
    assert process.nil?
    process = createProcess("foo\nbar\nbazeCONNECT", "127.0.0.1", @port)
    assert process.nil?
    process = createProcess("", "127.0.0.1", @port)
    assert process.nil?
  end

  # A definition that logs on, wants its message back, and hangs up.
  def echoed(beginString, answer = "35=A")
    "iCONNECT\nI8=#{beginString}\00135=A\001\nE8=#{beginString}\001#{answer}\001\niDISCONNECT\n"
  end

  # Runs Runner.rb as the program it is. Each definition is a text, or nil for one that is not there. The block gets
  # the BeginString of each message, on a thread of its own, before the message is sent back.
  def run_definitions(*definitions, &received)
    server = Thread.new do
      loop do
        Thread.new(@listener.accept) do |socket|
          text = socket.gets("\00110=")
          if text # createProcess only looks whether something listens
            text += socket.gets("\001")
            received.call(text[/8=([^\001]*)/, 1]) if received
            socket.write(text)
            socket.read
          end
        ensure
          socket.close
        end
      end
    end
    Dir.mktmpdir do |folder|
      names = definitions.each_with_index.map do |text, i|
        name = File.join(folder, "#{i}.def")
        File.binwrite(name, text) if text
        name
      end
      output, status = Open3.capture2e("ruby", "-I.", "Runner.rb", "127.0.0.1", @port.to_s, *names)
      return output.gsub(folder + "/", ""), status.exitstatus
    end
  ensure
    server.kill
  end

  # A server that answers only once it has heard from both sessions.
  def test_sessionsRunSideBySide
    heard, lock, changed = [], Mutex.new, ConditionVariable.new
    output, status = run_definitions(echoed("FIX.4.0"), echoed("FIX.4.1")) do |session|
      lock.synchronize do
        heard << session
        changed.broadcast
        limit = Time.now + 20
        changed.wait(lock, 1) while heard.uniq.size < 2 && Time.now < limit
        raise "only heard from #{heard}" if heard.uniq.size < 2
      end
    end
    assert_match(/^2 tests passed$/, output)
    assert_equal(0, status)
  end

  # They would cut in on each other.
  def test_definitionsOfOneSessionRunOneAfterAnother
    running, most, lock = 0, 0, Mutex.new
    definitions = ["FIX.4.2", "FIX.4.2", "FIXT.1.1", "FIX.4.2"].map { |session| echoed(session) }
    output, status = run_definitions(*definitions) do |session|
      next unless session == "FIX.4.2"
      lock.synchronize { most = [most, running += 1].max }
      sleep 0.5
      lock.synchronize { running -= 1 }
    end
    assert_equal(1, most)
    assert_equal(["0.def", "1.def", "3.def"], output.lines.map(&:chomp) & ["0.def", "1.def", "3.def"])
    assert_match(/^4 tests passed$/, output)
    assert_equal(0, status)
  end

  # One that logged on with a second session would cut in on that session's own.
  def test_noDefinitionLogsOnWithTwoSessions
    names = Dir["definitions/server/**/*.def"]
    strays = names.reject do |name|
      logons = File.binread(name).lines.grep(/^I.*\00135=A\001/)
      (logons.map { |line| line[/8=([^\001]*)/, 1] } - [sessionOf(name)]).empty?
    end
    assert_operator(names.size, :>, 0)
    assert_equal([], strays)
  end

  # And the next one of its session still runs.
  def test_aFailureNamesItsDefinition
    heard = Queue.new
    definitions = [echoed("FIX.4.0"), echoed("FIX.4.1", "35=5"), echoed("FIX.4.1")]
    output, status = run_definitions(*definitions) { |session| heard << session }
    assert_equal(3, heard.size)
    assert_match(/^1\.def: FAILED\n    line    : 3\n    reason  : .*\n    expected: 8=FIX\.4\.1\|/, output)
    assert_match(/^FAILED 1 out of 3 tests$/, output)
    assert_equal(1, status)
  end

  def test_aDefinitionThatCannotBeOpenedFailsAlone
    heard = Queue.new
    output, status = run_definitions(echoed("FIX.4.0"), nil, echoed("FIX.4.0")) { |session| heard << session }
    assert_equal(2, heard.size)
    assert_match(/^1\.def: FAILED\nNo such file or directory/, output)
    assert_match(/^FAILED 1 out of 3 tests$/, output)
    assert_equal(1, status)
  end

  def test_aRunWithoutADefinitionFails
    output, status = run_definitions
    assert_equal("FAILED: no definition to run\n", output)
    assert_equal(1, status)
  end

  # An exit status has eight bits, and 256 has none of them.
  def test_256FailuresFail
    output, status = run_definitions(*[nil] * 256)
    assert_match(/^FAILED 256 out of 256 tests$/, output)
    assert_equal(1, status)
  end
end
