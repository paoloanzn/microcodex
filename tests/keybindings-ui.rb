#!/usr/bin/env ruby
# frozen_string_literal: true

# Exercises both common Option+Arrow encodings through the real terminal UI.
# The mock server verifies the final prompt, which makes cursor movement
# observable without depending on rendered screen escape sequences. Then a
# mouse drag over the transcript must copy its text through OSC 52. Last, Up
# and Down recall the messages; the server verifies the two sent that way. One
# of them holds a character that arrives in two parts. Ctrl-G then dictates the
# end of a message, after a recorder that fails and a recording that is
# discarded. At the end, the window is resized while a frame is being written,
# which the UI must survive.

require "base64"
require "io/console"
require "pty"
require "timeout"

abort "usage: keybindings-ui.rb APP" unless ARGV.length == 1

ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

PTY.spawn(ARGV.fetch(0)) do |reader, writer, pid|
  reader.winsize = [24, 80]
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

  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") }
  end

  writer.write("alpha gamma")
  writer.write("\x1bbX")       # Option+Left as Meta-b, then insert X.
  writer.write("\x1bf!")       # Option+Right as Meta-f, then insert !.
  writer.write("\x1b[1;3DY")   # Option+Left as a modified arrow, then insert Y.
  writer.write("\x05\x1b\x7f") # End, then Option+Backspace removes YXgamma!.

  writer.write("top\x0amiddle\x0abottom")
  writer.write("\x1b[A2")      # Up to the end of middle, then insert 2.
  writer.write("\x1b[A1")      # Up to the same column on the first line.
  writer.write("\x1b[BD")      # Down to the end of the shorter middle line.
  writer.write("\x1b[B3")      # Down to the end of the shorter bottom line.
  writer.write("\r")
  writer.flush

  sleep 0.5
  # SGR mouse reports: press at the top-left cell, drag below the
  # transcript, release. The drag must select the whole transcript.
  writer.write("\x1b[<0;1;1M\x1b[<32;40;10M\x1b[<32;80;20M\x1b[<0;80;20m")
  writer.flush
  copied = nil
  begin
    Timeout.timeout(5) do
      until copied
        sleep 0.02
        encoded = mutex.synchronize { output[/\x1b\]52;c;([A-Za-z0-9+\/=]*)\x07/, 1] }
        copied = Base64.strict_decode64(encoded).force_encoding("UTF-8") if encoded
      end
    end
  rescue Timeout::Error
    warn "dragging over the transcript did not copy it through OSC 52"
  end
  ["alpha t1op", "bottom3", "Keys received"].each do |text|
    warn "the copied selection lacks #{text.inspect}: #{copied.inspect}" if copied && !copied.include?(text)
  end
  warn "the copied selection keeps trailing spaces" if copied&.match?(/ $/)

  writer.write("dra")
  writer.write("\x1b[A")       # Up must not replace typed text.
  writer.write("ft\r")
  writer.flush
  sleep 0.5
  writer.write("\x1b[A")       # Up recalls "draft".
  writer.write("\x1b[A")       # Up recalls the older message, of three lines.
  writer.write("\x1b[B\x1b[B") # Down returns to "draft", then to nothing.
  writer.write("\x1b[A\x1b[A!") # Edit the older message.
  writer.write("\x1b[A\x1b[A\x1b[A\x05?") # Edited, so Up only moves to its first line.
  writer.flush
  sleep 0.5
  writer.write("\xe6")         # Alone, so that the UI reads only this byte.
  writer.flush
  sleep 0.5                    # Longer than the UI waits for input.
  writer.write("\x97\xa5")     # The rest of "日".
  writer.write("\r")
  writer.flush
  sleep 0.5

  recordings = File.join(ENV.fetch("PATH").split(":").first, "recordings")
  wait_for = lambda do |text|
    Timeout.timeout(5) { sleep 0.02 until mutex.synchronize { output.include?(text) } }
  rescue Timeout::Error
    abort "#{text.inspect} did not appear after #{mutex.synchronize { output[-600..] }.inspect}"
  end
  start_recording = lambda do |number|
    writer.write("\x07")
    writer.flush
    Timeout.timeout(5) { sleep 0.02 until File.exist?(recordings) && File.readlines(recordings).length == number }
  end
  start_recording.call(1)      # Its recorder fails, which must end the dictation.
  wait_for.call("arecord")
  writer.write("say:")
  start_recording.call(2)
  writer.write("\x1b")         # Esc discards the recording and keeps the text.
  writer.flush
  sleep 0.6
  start_recording.call(3)
  writer.write("\x07")
  writer.flush
  wait_for.call("speech")
  writer.write("\r")
  writer.flush
  sleep 0.5

  # The last reply is long. Without a reader, a frame with all of it fills the
  # terminal's buffer, so the UI waits in the middle of its write. The next
  # resize interrupts that.
  mutex.synchronize do
    reader.winsize = [400, 400]
    sleep 0.5
    reader.winsize = [24, 80]
    sleep 0.2
  end
  sleep 0.5

  writer.write("\x11")
  writer.flush
  _, status = Process.wait2(pid)
  drain.join
  copy_ok = copied && ["alpha t1op", "bottom3", "Keys received"].all? { |text| copied.include?(text) } &&
            !copied.match?(/ $/)
  exit(copy_ok ? (status.exitstatus || 1) : 1)
end
