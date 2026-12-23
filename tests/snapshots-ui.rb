#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives /rewind and /fork with workspace snapshots through the real terminal
# UI, in a git repository whose notes.txt starts as "original". The mock
# server checks what each request sends; this script checks the file on disk.

require "io/console"
require "pty"
require "timeout"

abort "usage: snapshots-ui.rb APP MOCK_DIR" unless ARGV.length == 2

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

  # Only changed cells are drawn, so a text arrives in pieces when a letter of it
  # was already there. Ctrl-L draws every cell again except the blank ones, so
  # cursor movements and spaces are left out of the comparison.
  wait_for_text = lambda do |text|
    Timeout.timeout(5) do
      until mutex.synchronize { output.gsub(/\e(\[[0-9;?]*[A-Za-z]|\(B)|[\x0f ]/, "") }.include?(text.delete(" "))
        sleep 0.05
        writer.write("\f")
      end
    end
  end
  # git restores a file by deleting and recreating it, so it can be missing
  # for a moment.
  read_notes = -> { File.read("notes.txt") rescue nil }
  wait_for_notes = lambda do |text|
    Timeout.timeout(5) { sleep 0.02 until read_notes.call == text }
  end
  Timeout.timeout(5) { sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") } }
  wait_for_text.call("PR #7 checks passed") # The footer shows what gh reports.

  # Turn 1 changes notes.txt through the edit tool.
  type.call("Change the notes\r")
  wait_for_text.call("Notes changed")
  wait_for_text.call("1 file changed, 1 insertion(+), 1 deletion(-)")
  wait_for_text.call("20 new tokens")
  wait_for_notes.call("changed\n")

  # The rewind picker opens on turn 1; the files picker opens on "Chat and
  # files". The file goes back, and the message returns to the composer.
  sleep 0.5
  type.call("/rewind\r")
  wait_for_text.call("Rewind to")
  type.call("\r")
  wait_for_text.call("Chat and files")
  type.call("\r")
  wait_for_notes.call("original\n")
  type.call("\r") # Sends "Change the notes" again; this time nothing is written.
  wait_for_text.call("Left alone")

  # Turn 2 writes the file again.
  sleep 0.5
  type.call("Write second\r")
  wait_for_text.call("Second written")
  wait_for_notes.call("second\n")

  # Fork from turn 2, choosing "Chat only": the file stays as it is, and the
  # new conversation holds only turn 1 before the message is sent again.
  # The files picker's labels are already on screen from the rewind, and only
  # changed cells are redrawn, so give it time to open instead.
  sleep 0.5
  type.call("/fork\r")
  wait_for_text.call("Fork from")
  type.call("\r")
  sleep 0.5
  type.call("\x1b[B\r")
  wait_for_text.call("Forked from conversation")
  type.call("\r")
  Timeout.timeout(10) { sleep 0.02 until File.exist?(request_file(mock_dir, 6)) }
  wait_for_text.call("Forked reply")
  raise "/fork with chat only changed the files" unless File.read("notes.txt") == "second\n"

  type.call("/quit\r")
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
