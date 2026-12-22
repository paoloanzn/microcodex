#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives the real termbox UI through a PTY. The scenario-specific mock server
# validates the next API request in detail. With STEER, "continue" is sent while
# the turn runs, and Esc alone must deliver it.

require "io/console"
require "pty"
require "timeout"

abort "usage: interrupt-ui.rb APP PROMPT READY CONTINUED [STEER]" unless ARGV.length.between?(4, 5)

app, prompt, ready_file, continued_file, steer = ARGV

# GitHub Actions does not set TERM for non-interactive steps. The application
# still runs inside a real PTY here, so provide a matching terminal type when
# the parent environment has none.
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

PTY.spawn(app) do |reader, writer, pid|
  writer.winsize = [40, 120]
  output = "".b
  drain = Thread.new do
    loop do
      output << reader.readpartial(4096).b
    end
  rescue EOFError, Errno::EIO
    nil
  end

  # Text typed before the UI has set up the terminal is lost.
  Timeout.timeout(10) { sleep 0.02 until output.include?("\x1b[?2004h") }
  writer.write("#{prompt}\r")
  writer.flush
  Timeout.timeout(10) { sleep 0.02 until File.exist?(ready_file) }
  if steer
    writer.write("continue\r")
    writer.flush
    Timeout.timeout(10) { sleep 0.02 until output.include?("message waiting") }
    output.clear
  end
  writer.write("\x1b")
  writer.flush

  # Keep Enter idempotently retrying while the interrupted worker winds down.
  # The input itself is typed once and remains buffered if the first Enter lands
  # before the future has been collected.
  sleep 0.3
  writer.write("continue") unless steer
  writer.flush
  Timeout.timeout(10) do
    until File.exist?(continued_file)
      writer.write("\r") unless steer
      writer.flush
      sleep 0.2
    end
  end

  abort "the steering message is not in the transcript" if steer && !output.include?("continue")

  sleep 0.2
  writer.write("\x11")
  writer.flush
  _, status = Process.wait2(pid)
  drain.join
  exit(status.exitstatus || 1)
end
