require 'test/unit'

# With SHARE=2/3 every third of these files, from the second on: test/lanes.sh divides the suite that way (#392).
share, shares = ENV.fetch('SHARE', '1/1').split('/').map { |number| Integer(number) }
raise "no such share: #{ENV['SHARE']}" unless share.between?(1, shares)

%w[
  TestPortsTestCase
  HiddenNamesTestCase
  DataDictionaryTestCase
  DictionaryTestCase
  FieldBaseTestCase
  MessageStoreTestCase
  MessageTestCase
  TimeTestCase
  SessionSettingsTestCase
  SessionIDTestCase
  ViewTestCase
  EndedViewTestCase
  CallbackViewTestCase
  TransportViewTestCase
  SignalTrapTestCase
  ExceptionTestCase
  ExceptionLeakTestCase
  TransportTestCase
  ExitTestCase
  ForkTestCase
  StopTestCase
  StartStopTestCase
  CloseTestCase
  GvlSkipTestCase
  HeldMutexTestCase
  DispatchedCallTestCase
  CallbackThreadTestCase
  SkippedCallbackTestCase
  CallbackErrorTestCase
  ReentrantCallbackTestCase
  KillTestCase
  TransportGcTestCase
  RunningTestCase
  AppGcTestCase
  SynchronizedApplicationTestCase
  ScriptLogFactoryTestCase
  RubyLogFactoryDeleteTestCase
  MnThreadsTestCase
].each_with_index do |name, i|
  require "test/#{name}" if i % shares == share - 1
end
