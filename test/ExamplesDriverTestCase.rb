require 'open3'
require 'test/unit'
require 'tmpdir'

# runexamples.sh's driver against a stand-in for tradeclient. The real one
# writes its menu and prompts from one thread and the engine's messages and log
# lines from others, so a line written in several pieces can arrive with another
# thread's text inside it. The driver took such a reply for a lost order (#319).
class ExamplesDriverTestCase < Test::Unit::TestCase
  # The configuration file is Ruby here: the methods in which a test differs.
  STANDIN = <<~'RUBY'
    #!/usr/bin/env ruby
    $stdout.sync = true

    MENU = "\n1) Enter Order\n5) Quit\nAction: "
    HEARTBEAT = "<20261224-04:59:07, FIX.4.2:CLIENT1->EXECUTOR, incoming>\n  (8=FIX.4.2|9=55|35=0|34=9|10=000|)\n"

    def report(id) = "8=FIX.4.2\x019=60\x0135=8\x0134=2\x0111=#{id}\x0139=2\x0110=000\x01"
    def ask(*pieces) = (print "\n", *pieces; $stdin.gets.to_s.chomp)

    def logon(version) = print("\nLogon - ", "#{version}:CLIENT1->EXECUTOR", "\n")
    def logons = (logon 'FIX.4.2'; print MENU; logon 'FIX.4.3')
    def confirm(question) = ask(question, "?: ")
    def quantity = ask('OrderQty: ')
    def refuse = print("Message Not Sent: not a valid number", MENU)
    def reply(id) = print("\nIN: ", report(id), "\n", MENU)

    load ARGV[0]

    logons
    while $stdin.gets.to_s.chomp == '1'
      ask 'BeginString: '
      id = ask 'ClOrdID: '
      next refuse unless quantity.match?(/\A\d+\z/)

      confirm 'Use a TargetSubID'
      confirm 'Send order'
      reply id
    end
  RUBY

  # Returns what the driver printed and whether it was content, by default with
  # an order on each of two sessions.
  def drive(methods = '', versions: '34')
    Dir.mktmpdir do |dir|
      Dir.mkdir("#{dir}/cfg")
      File.write("#{dir}/cfg/client.cfg", methods)
      File.write("#{dir}/tradeclient", STANDIN)
      File.chmod(0755, "#{dir}/tradeclient")
      # Within a minute: a driver that never ended once held CI for three hours.
      output, status = Open3.capture2e('timeout', '-k', '5', '60', 'python3', "#{__dir__}/examples_driver.py",
                                       "#{dir}/tradeclient", "#{dir}/cfg/client.cfg", 'EXECUTOR', versions)
      [output, status.success?]
    end
  end

  def test_answered
    output, content = drive
    assert(content, output)
    assert_match(/\A3: ExecutionReport for ORDER3\d+\n4: ExecutionReport for ORDER4\d+\n\z/, output)
  end

  def test_menuInsideTheReply
    output, content = drive('def reply(id) = print("\nIN: ", MENU, report(id), "\n")')
    assert(content, output)
  end

  def test_logLineInsideAPrompt
    output, content = drive('def confirm(question) = ask(question, "\n", HEARTBEAT, "?: ")')
    assert(content, output)
  end

  # The log shows a message before the session has checked it, so its copy does
  # not prove that the application saw the reply. The driver shows what it read.
  def test_replyInTheLogOnly
    output, content = drive(<<~'RUBY', versions: '3')
      def reply(id)
        print "<20261224-04:59:07, FIX.4.2:CLIENT1->EXECUTOR, incoming>\n  (", report(id).tr("\x01", '|'), ")\n", MENU
        # No more to come, which spares the driver its timeout.
        [$stdout, $stderr].each { |io| io.reopen(File::NULL) }
      end
    RUBY
    assert(!content, output)
    assert_match(/^3: FAILED, no ExecutionReport for (ORDER3\d+)\..*^  \(8=FIX\.4\.2\|9=60\|35=8\|34=2\|11=\1\|/m, output)
  end

  # A word typed for the quantity ends that order alone (#320).
  def test_menuAgainAndAgainAfterAWord
    output, content = drive('def refuse = 3.times { print MENU }')
    assert(!content, output)
    assert_match(/\AFAILED, the menu again and again after a word typed for OrderQty\./, output)
  end

  # The driver took the menu for the beginning of another order, for ever.
  def test_neverAsksForTheQuantity
    output, content = drive('def quantity = "100"')
    assert(!content, output)
    assert_match(/\AFAILED, tradeclient did not ask for OrderQty\./, output)
  end

  def test_endsWithAFailure
    output, content = drive('at_exit { exit!(3) }')
    assert(!content, output)
    assert_match(/^4: ExecutionReport for .*^FAILED, tradeclient exited with status 3\./m, output)
  end

  # An order sent before its session's logon is never answered. The driver used
  # to wait for the first logon and two seconds more.
  def test_everySessionLogsOnFirst
    output, content = drive(<<~'RUBY')
      def logons
        logon 'FIX.4.2'
        print MENU
        abort "\nanswered before the second logon" if IO.select([$stdin], nil, nil, 2.5)
        logon 'FIX.4.3'
      end
    RUBY
    assert(content, output)
  end
end
