#****************************************************************************
# Copyright (c) 2001-2014
#
# This file is part of the QuickFIX FIX Engine
#
# This file may be distributed under the terms of the quickfixengine.org
# license as defined by quickfixengine.org and appearing in the file
# LICENSE included in the packaging of this file.
#
# This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
# WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
#
# See http://www.quickfixengine.org/LICENSE for licensing information.
#
# Contact ask@quickfixengine.org if any conditions of this licensing are
# not clear to you.
#****************************************************************************

require './ReflectorClient'
require './Comparator'
require './ReflectorServer'

def extendProcess(c)

  def c.errorAction(lineNum, line)
    report = "    line    : #{lineNum}\n#{$!.to_s}\n"
    raise report
  end

  def c.compareAction(e, a)
    if( !defined? @patterns )
      @patterns = "10=\\d{1,3}\n52=\\d{8}-\\d{2}:\\d{2}:\\d{2}\n";
    end
    if( !defined? @comp )
      @comp = Comparator.new(@patterns)
    end

    if( !@comp.compare(e,a) )
       e.tr!("\001", "|")
       a.tr!("\001", "|")
       report =  "    reason  : #{@comp.reason}\n"
       report += "    expected: #{e}\n"
       report += "    received: #{a}"
       raise report
    end
  end
    
  def c.patterns=(p)
    @patterns = p
  end

  c.patterns = File.open("definitions/fields.fmt", "r")
end

def createProcess(file, address, port)
  # The harness as the client (iCONNECT) connects to the engine under test, so
  # wait for it to listen; as the server (eCONNECT) it listens itself, on the
  # port given, and the engine connects to it (#146).
  mode = nil
  file.each_line do
    | line |
    if line =~ /^i\d*,?CONNECT/ then
      mode = :client
      break
    elsif line =~ /^e\d*,?CONNECT/ then
      mode = :server
      break
    end
  end
  return nil if mode.nil?

  if mode == :client
    (1...30).each do
      | num |
      begin
        socket = TCPSocket.new(address, port);
      rescue
      end

      if socket == nil
        sleep 1
        next
      else
        socket.close
        break
      end
    end
    return ReflectorClient.new(file, address, port)
  end
  return ReflectorServer.new(file, address, port)
end

# The session of at that a definition uses, told by the BeginString of its first message: at has a session for each
# (setup.sh), and no definition logs on with another. Those that listen themselves share a port instead. What cannot
# be read has no session, and runDefinition says why.
def sessionOf(name)
  File.foreach(name, mode: "rb") do
    | line |
    return "eCONNECT" if line =~ /^e\d*,?CONNECT/
    return $1 if line =~ /^I(?:\d,)?8=([^\001]*)/
  end
  return nil
rescue SystemCallError
  return nil
end

# Returns nil if the definition passed, and else what went wrong. That is any error: a definition that cannot be
# opened used to end the whole run, which then passed (#391).
def runDefinition(name, address, port)
  file = File.open(name, "r")
  process = createProcess(file, address, port)
  return "    Test definition did not contain iCONNECT or eCONNECT" if process.nil?
  file.rewind
  extendProcess(process)
  sleep(0.1)
  begin
    process.start
  ensure
    process.stop
  end
  return nil
rescue => error
  return error.to_s
ensure
  file.close if file
end

# Runs the definitions of one session one after another, and those of different sessions at the same time: most of a
# run is two definitions for each FIX version that wait for heartbeats (#390). Returns how many failed.
def runDefinitions(names, address, port)
  failed = Queue.new
  threads = names.group_by { |name| sessionOf(name) }.values.map do
    | group |
    Thread.new do
      group.each do
        | name |
        STDOUT.write("#{name}\n")
        report = runDefinition(name, address, port)
        next if report.nil?
        failed.push(name)
        # With its name and in one piece, since the other groups print meanwhile.
        STDOUT.write("#{name}: FAILED\n#{report.chomp}\n")
      end
    end
  end
  threads.each { |thread| thread.join }
  return failed.size
end

# Runs the definitions named on the command line only when run as a script, so
# the harness's own tests (test.rb) can load this file (#135). The guard it had
# came after the exit, with nothing in it.
if __FILE__ == $0
  STDOUT.sync = true
  address, port, *names = ARGV
  failures = runDefinitions(names, address, port)
  if names.empty?
    puts "FAILED: no definition to run"
  elsif failures != 0
    puts "FAILED #{failures} out of #{names.size} tests"
  else
    puts "#{names.size} tests passed"
  end
  # Not the number of failures: the system keeps eight bits of it, and 256 would be 0.
  exit !names.empty? && failures == 0
end
