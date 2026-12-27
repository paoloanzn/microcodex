#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives a bracketed multiline paste through the real terminal UI. The mock
# server separately verifies that submission receives the full original text.
# With "images" it instead attaches images in every way the composer has.

require "io/console"
require "pty"
require "timeout"

abort "usage: paste-ui.rb APP [images]" unless [1, 2].include?(ARGV.length)

ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?
paste = "before\n#{"x" * 1001}\nafter"
placeholder = "[Pasted Content #{paste.length} chars]"
# What is typed, and what the screen must show then. The terminal can draw a
# space as a move of the cursor, so these have none.
steps = if ARGV[1] == "images"
          dropped = "\x1b[200~#{Dir.pwd}/a\\ dropped.gif \x1b[201~"
          [[dropped, "#1]"], [", ", nil], [dropped, "#2]"], ["\x7f", nil],
           ["@DCF", "docs/found.gif"], ["\t", "#3]"],
           ["@space", "space.txt"], ["\r", "space.txt\""], [" \x16", "#4]"]]
        else
          [["\x1b[200~#{paste}\x1b[201~", placeholder]]
        end
output = +""
mutex = Mutex.new

PTY.spawn(ARGV.fetch(0)) do |reader, writer, pid|
  writer.winsize = [24, 80]
  drain = Thread.new do
    loop do
      chunk = reader.readpartial(4096)
      mutex.synchronize { output << chunk }
    end
  rescue EOFError, Errno::EIO
    nil
  end

  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") }
  end
  steps.each do |keys, shown|
    mutex.synchronize { output.clear }
    writer.write(keys)
    writer.flush
    Timeout.timeout(5) do
      sleep 0.02 until mutex.synchronize { shown.nil? || output.include?(shown) }
    end
  end

  writer.write("\r")
  writer.flush
  sleep 0.5
  writer.write("\x11")
  writer.flush
  _, status = Process.wait2(pid)
  drain.join
  exit(status.exitstatus || 1)
end
