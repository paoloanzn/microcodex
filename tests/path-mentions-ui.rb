#!/usr/bin/env ruby
# frozen_string_literal: true

# Types `@` and `$` mentions in the real terminal UI, in the working directory that
# 014-path-mentions.sh makes. The mock server checks each message, so the list
# is observed through what Enter and Tab insert.

require "io/console"
require "pty"
require "timeout"

abort "usage: path-mentions-ui.rb APP MOCK_DIR OUTSIDE" unless ARGV.length == 3

app, mock_dir, outside = ARGV
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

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
  Timeout.timeout(5) { sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") } }

  # The pause lets the folders be read before the next key.
  type = lambda do |*keys|
    keys.each do |text|
      writer.write(text)
      writer.flush
      sleep 0.2
    end
  end
  sent = 0
  send_message = lambda do |*keys|
    type.call(*keys, "\r")
    sent += 1
    Timeout.timeout(10) { sleep 0.02 until File.exist?(File.join(mock_dir, "request-#{sent}.txt")) }
    sleep 0.3
  end
  down = "\x1b[B"
  escape = "\x1b"

  # A quoted `@` in a sentence is no mention.
  send_message.call("what is \"@\"")
  # Enter inserts the best match, and Enter again sends.
  send_message.call("see @ALPH", "\r", "and @not-there")
  # Four levels below the window are searched, and no more.
  send_message.call("@edge", "\r", "@beyond")
  # Typing a folder slides the window there. Tab opens the selected folder.
  send_message.call("@one/beyond", "\r", "@on", "\t", down, "\t")
  # Hidden names and heavy folders need to be typed.
  send_message.call("@secret", " @package", " @.hid", "\t", "sec", "\r", "@node_modules/pack", "\r")
  # Anywhere on the disk, the home folder, and a name with a blank.
  send_message.call("@#{outside}/far", "\r", "@~/hom", "\r", "@spaced", "\r")
  # A link to a folder is not entered, so a loop ends. Letters match in order.
  send_message.call("@loop", "\r", "@srcaltx", "\r")

  # Deleting back to an earlier folder uses what was read before: a file made
  # since is not found until the mention is closed and opened again.
  type.call("@src/")
  File.write("src/later.txt", "")
  send_message.call("x", "\x7f", "later", " ", "@src/later", "\r")

  # Esc closes only the list, and Enter then sends the text as it is.
  send_message.call("@alpha", escape)
  # A recalled mention opens no list, so Up goes on to older messages.
  send_message.call("\x1b[A", "\x1b[A", "\x1b[A", "!")

  # `$` lists skills. Enter and Tab insert one, and Enter sends a full name.
  send_message.call("please $DEP", "\r", "staging")
  send_message.call("$dply", down, "\t", "now")
  send_message.call("$deploy")
  # Esc closes the list, and a variable of the shell opens none.
  send_message.call("$dep", escape)
  send_message.call("$HOME")
  # Up goes past a recalled `$dep`, and Down comes back to it, without a list.
  send_message.call("\x1b[A", "\x1b[A", "\x1b[A", down, "!")

  type.call("\x11")
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
