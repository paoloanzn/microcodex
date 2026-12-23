#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives the slash commands through the real terminal UI. Check /status in
# the transcript; the mock server checks each request's model, effort and input.

require "io/console"
require "pty"
require "timeout"

abort "usage: slash-commands-ui.rb APP MOCK_DIR" unless ARGV.length == 2

app, mock_dir = ARGV
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

def request_file(mock_dir, number)
  File.join(mock_dir, "request-#{number}.txt")
end

PTY.spawn(app) do |reader, writer, pid|
  writer.winsize = [24, 100]
  output = +""
  mutex = Mutex.new
  drain = Thread.new do
    loop do
      chunk = reader.readpartial(4096)
      mutex.synchronize { output << chunk }
    end
  rescue EOFError, Errno::EIO
    nil
  end

  type = lambda do |text|
    writer.write(text)
    writer.flush
    sleep 0.1
  end

  wait_for_text = lambda do |text|
    Timeout.timeout(5) { sleep 0.02 until mutex.synchronize { output.include?(text) } }
  end
  wait_for_text.call("\x1b[?2004h")

  type.call("/compact extra\r")
  wait_for_text.call("'/compact' takes no arguments")
  type.call("/compact\r")
  wait_for_text.call("There are no completed turns to compact")

  type.call("/copy\r")
  wait_for_text.call("There is no answer to copy")

  type.call("/st\r")          # Enter in the menu runs the selected /status.
  type.call("/eff\r")         # Opens the effort picker on the current "medium".
  type.call("\x1b[B\r")       # Down to "high", then choose it.
  type.call("/new extra\r")   # Rejected: /new takes no arguments.
  type.call("/etc/hosts is fine\r") # Not a command, so it is sent.

  # The mock holds the first reply, so the turn is still running here.
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 1)) }
  type.call("/new\r")         # Rejected while a turn is running.
  type.call("/compact\r")
  wait_for_text.call("'/compact' is not available while a turn is running")

  # Enter is refused until the first turn has been collected, so retry it.
  type.call("second")
  Timeout.timeout(10) do
    until File.exist?(request_file(mock_dir, 2))
      type.call("\r")
      sleep 0.1
    end
  end

  wait_for_text.call("46% context") # The footer follows the reported usage.
  sleep 0.5
  type.call("/status\r")
  wait_for_text.call("120,000 of 258,400 tokens (46.4%)")
  type.call("/copy\r")
  wait_for_text.call("\x1b]52;c;#{["Command test reply"].pack("m0")}\x07")
  type.call("/effort low\r")
  type.call("/model nope\r")  # Rejected: not in the models catalog.
  type.call("/mod\r")         # Opens the model picker on the current "gpt-6.3-astra".
  type.call("\x1b[B\r")       # Down to "gpt-6.2-sol", then choose it.
  type.call("/new\r")
  type.call("third\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 3)) }

  sleep 0.5
  type.call("/compact\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(File.join(mock_dir, "interrupt-ready")) }
  type.call("\x03")
  wait_for_text.call("Context compaction interrupted")
  type.call("/comp\r")        # Retry from the completion menu.
  wait_for_text.call("Context compacted")
  type.call("after compact\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 6)) }

  # Rewind past the compaction: the picker opens on the newest message, Up
  # selects "third", and Enter puts it back in the composer to edit.
  sleep 0.5
  type.call("/rewind 9\r")
  wait_for_text.call("There is no saved turn 9")
  type.call("/rewind\r")
  type.call("\x1b[A\r")
  type.call(" again\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 7)) }

  # ask_user_question, in a new conversation so the files checked above stay
  # as they are. The questions open once the turn ends. "2" picks the second
  # option; then "1" and Space toggle Linux and macOS, and typing fills the
  # "Other" row. The answers go out as the next message.
  sleep 0.5
  type.call("/new\r")
  type.call("Ask me\r")
  wait_for_text.call("[Storage]")
  type.call("2")
  wait_for_text.call("[Platforms]")
  type.call("1")
  type.call("\x1b[B")
  type.call(" ")
  type.call("BSD\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 10)) }
  # Ctrl-C closes the next questions without sending anything. Their first
  # option description wraps; its last words sit on the second row.
  wait_for_text.call("[Again]")
  wait_for_text.call("report back")
  type.call("\x03")
  # Only changed cells are redrawn, so a letter already on screen can be
  # missing from the output: match a word the earlier frames never showed.
  wait_for_text.call("dismissed")

  # /resume lists the two earlier conversations, last used first. Down selects
  # the first conversation, which also brings its model back.
  type.call("/model gpt-6.3-astra\r")
  type.call("/resume nope\r")
  wait_for_text.call("Conversation 'nope' was not found")
  type.call("/resume\r")
  wait_for_text.call("m ago")
  type.call("\x1b[B\x1b") # Cancelling keeps the open conversation.
  sleep 0.5 # Let the lone Escape time out.
  type.call("kept\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 12)) }
  sleep 0.5
  type.call("/resume\r")
  sleep 0.5 # The worker lists the conversations before the picker opens.
  type.call("\x1b[B\r")
  type.call("fourth\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 13)) }
  sleep 0.5

  type.call("/quit\r")
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
