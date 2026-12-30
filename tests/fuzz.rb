#!/usr/bin/env ruby
# frozen_string_literal: true

# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0

# Session fuzzer: runs the real terminal UI through random sessions against a
# fake model, and checks rules that must hold in every session. How to run and
# extend it is in docs/development/fuzzing.md.
#
#   Scenario         what the user does and what the model replies, as plain data
#   ModelServer      plays the replies, and records the requests
#   TerminalSession  runs the program in a terminal, and records every launch
#   CHECKS           rules over the finished Run; none of them drives anything
#   Runner           runs one scenario: connects the parts above and cleans up
#   Shrinker         makes a failing scenario smaller, through the Runner
#   Campaign         runs many seeds in parallel and saves the failures
#
# To add an action, a reply or a check, add an entry to ACTIONS, REPLIES or
# CHECKS.

require "etc"
require "io/console"
require "io/wait"
require "optparse"
require "pty"
require "securerandom"
require "tmpdir"

module Fuzz; end # Tells mock-server.rb to define its helpers only.
require_relative "mock-server"

module Fuzz
  # ---------------------------------------------------------------- scenario

  # One kind of step. generate: returns its arguments, which must survive JSON.
  # perform: carries them out, on a TerminalSession or a ReplyStream.
  Step = Struct.new(:weight, :generate, :perform, keyword_init: true)

  # A terminal title change. Model and tool text holds it, and the program must
  # never pass it on to the terminal.
  INJECTION = "\e]0;FUZZ-INJECTION\a"

  TYPED_TEXT = ["hello", " ", "fix the bug", "/", "@", "é", "日本語", "👩‍👩‍👧", "e\u0301", "مرحبا", "`code`", "\\", "a" * 90,
                "1", "2", "/etc/hosts is wrong"].freeze
  MODEL_TEXT = (TYPED_TEXT + ["\n", "\n\n", "# Title\n", "- item\n  - nested\n", "1. one\n2. two\n", "```sh\nls -la | wc\n",
                              "```\n", "| a | b |\n|---|---|\n| 1 | 日本 |\n", "> quote\n", "**bold", "[link](http://x)",
                              "\t", "\r", "\u0000", "\u200b", "\u009b31m", INJECTION, "word " * 60]).freeze
  KEYS = {
    "enter" => "\r", "newline" => "\n", "escape" => "\e", "tab" => "\t", "backspace" => "\x7f", "delete" => "\e[3~",
    "up" => "\e[A", "down" => "\e[B", "right" => "\e[C", "left" => "\e[D", "home" => "\e[H", "end" => "\e[F",
    "page-up" => "\e[5~", "page-down" => "\e[6~", "alt-left" => "\e[1;3D", "alt-right" => "\e[1;3C",
    "alt-backspace" => "\e\x7f", "ctrl-a" => "\x01", "ctrl-c" => "\x03", "ctrl-d" => "\x04", "ctrl-e" => "\x05", "ctrl-g" => "\a",
    "ctrl-k" => "\x0b", "ctrl-l" => "\f", "ctrl-r" => "\x12", "ctrl-t" => "\x14", "ctrl-u" => "\x15", "ctrl-w" => "\x17"
  }.freeze
  COMMANDS = ["/status", "/model", "/model gpt-6.2-astra", "/model none", "/effort", "/effort high", "/context",
              "/context 20000", "/context default", "/fast", "/fast off", "/compact", "/compact", "/rewind", "/rewind 1", "/rewind 2 files", "/rewind 2 chat", "/rewind 99999999999999999999", "/fork",
              "/fork 1 chat", "/fork 2 files", "/resume", "/resume", "/resume none", "/new", "/new extra", "/copy", "/ps",
              "/quit"].freeze
  SIZES = [[1, 1], [2, 3], [5, 20], [24, 80], [40, 120], [200, 400]].freeze

  # They run for real, so each one only touches the run's own project directory
  # and ends by itself.
  SHELL_COMMANDS = ["printf ok", "exit 3", "sleep 0.3", "sleep 20", "echo line >> notes.txt", "cat notes.txt",
                    "rm notes.txt", "seq 1 4000", "printf '\\377\\376\\000\\001'", "printf '\\033]0;FUZZ-INJECTION\\007'",
                    "trap '' INT TERM; sleep 20", "echo err >&2; exit 1", "kill -9 $$", ""].freeze
  TOOL_CALLS = {
    "bash" => ->(rng) { {command: SHELL_COMMANDS.sample(random: rng), background: rng.rand < 0.25} },
    "write" => ->(rng) { {path: "file-#{rng.rand(4)}.txt", content: Fuzz.text(rng, MODEL_TEXT)} },
    "read" => ->(rng) { {path: ["notes.txt", "missing", "."].sample(random: rng), offset: rng.rand(9), limit: 4096} },
    "edit" => ->(rng) { {path: "notes.txt", old_content: "line", new_content: Fuzz.text(rng, MODEL_TEXT)} },
    "glob" => ->(rng) { {pattern: ["*", "**/*.txt", "[", ""].sample(random: rng)} },
    "ask_user_question" => lambda { |rng|
      {question_1: "Which one?", header_1: "Pick", options_1: "A: first\nB: second", multi_select_1: rng.rand < 0.5}
    },
    "missing_tool" => ->(_rng) { {} }
  }.freeze

  def self.text(rng, pool, length = 1..6)
    Array.new(rng.rand(length)) { pool.sample(random: rng) }.join
  end

  # Input can arrive in two pieces, split anywhere, with a pause between them on
  # a slow connection.
  def self.split(rng, limit)
    {"split" => rng.rand(limit), "pause_ms" => [0, 0, 60].sample(random: rng)}
  end

  # What a user, or the system around the program, can do.
  ACTIONS = {
    # A patient user: waits for the answer before and after the message. Without
    # these, few sessions get far enough to compact, rewind or resume much.
    "chat" => Step.new(weight: 24, generate: ->(rng) { {"text" => text(rng, TYPED_TEXT)} },
                       perform: lambda { |session, step|
                         session.clear_input
                         session.write("#{step["text"]}\r")
                         session.wait_idle
                       }),
    "command" => Step.new(
      weight: 14,
      # "choose": how often Enter accepts the picker that the command may open.
      generate: ->(rng) { {"text" => COMMANDS.sample(random: rng), "patient" => rng.rand < 0.8, "choose" => rng.rand(3)} },
      perform: lambda { |session, step|
        session.clear_input if step["patient"]
        [step["text"], *[""] * step["choose"]].each do |input|
          session.write("#{input}\r")
          session.wait_idle if step["patient"]
        end
      }
    ),
    # A user in a hurry: whatever runs or is open gets the keys.
    "message" => Step.new(weight: 12, generate: ->(rng) { {"text" => text(rng, TYPED_TEXT)} },
                          perform: ->(session, step) { session.write("#{step["text"]}\r") }),
    "type" => Step.new(weight: 8, generate: ->(rng) { {"text" => text(rng, TYPED_TEXT), **split(rng, 12)} },
                       perform: ->(session, step) { session.write_split(step["text"], step) }),
    "key" => Step.new(weight: 16, generate: ->(rng) { {"key" => KEYS.keys.sample(random: rng), "times" => rng.rand(1..3)} },
                      perform: ->(session, step) { session.write(KEYS.fetch(step["key"]) * step["times"]) }),
    "wait" => Step.new(weight: 14, generate: ->(rng) { {"ms" => [5, 30, 100, 400, 1200].sample(random: rng)} },
                       perform: ->(_session, step) { sleep step["ms"] / 1000.0 }),
    "paste" => Step.new(
      weight: 6, generate: ->(rng) { {"text" => text(rng, MODEL_TEXT - [INJECTION], 1..30), **split(rng, 40)} },
      perform: ->(session, step) { session.write_split("\e[200~#{step["text"]}\e[201~", step) }
    ),
    "mouse" => Step.new(
      weight: 6,
      generate: lambda { |rng|
        {"events" => Array.new(rng.rand(1..6)) { [[0, 32, 64, 65].sample(random: rng), rng.rand(1..130), rng.rand(1..45)] },
         **split(rng, 12)}
      },
      perform: lambda { |session, step|
        session.write_split("#{step["events"].map { |button, x, y| "\e[<#{button};#{x};#{y}M" }.join}\e[<0;5;5m", step)
      }
    ),
    # Dragging the edge of a window resizes it many times in a row.
    "resize" => Step.new(
      weight: 6,
      generate: ->(rng) { {"size" => SIZES.sample(random: rng), "drag" => [0, 0, 10, 40].sample(random: rng)} },
      perform: lambda { |session, step|
        rows, columns = step["size"]
        step["drag"].downto(0) do |distance|
          session.resize(rows + distance, columns + distance)
          sleep 0.005 if distance.positive?
        end
      }
    ),
    "bytes" => Step.new(weight: 3, generate: ->(rng) { {"hex" => rng.bytes(rng.rand(1..24)).unpack1("H*")} },
                        perform: ->(session, step) { session.write([step["hex"]].pack("H*")) }),
    "restart" => Step.new(
      weight: 5, generate: ->(rng) { {"how" => %w[quit term hup kill].sample(random: rng), "continue" => rng.rand < 0.8} },
      perform: lambda { |session, step|
        session.finish(step["how"])
        session.start(continue: step["continue"])
      }
    )
  }.freeze

  # How the bytes of a reply are cut up on their way, for the replies that have a body.
  def self.transport(rng)
    {"chunked" => rng.rand < 0.3, "piece" => [nil, nil, 1, 7, 100].sample(random: rng),
     "delay_ms" => [0, 0, 50, 300].sample(random: rng)}
  end

  # Most replies report a small context. A large one makes the program compact,
  # and the one before it makes it compact in the background.
  def self.usage(rng)
    [10, 10, 5_000, 200_000, 260_000].sample(random: rng)
  end

  def self.tool_calls(rng)
    Array.new(rng.rand(1..4)) do
      name, arguments = TOOL_CALLS.to_a.sample(random: rng)
      [name, rng.rand < 0.05 ? "{not json" : JSON.generate(arguments.call(rng))]
    end
  end

  def self.tool_call_events(reply, calls)
    items = calls.each_with_index.map do |(name, arguments), index|
      {type: "response.output_item.done",
       item: {type: "function_call", call_id: "call_#{reply.number}_#{index}", name: name, arguments: arguments}}
    end
    sse(*items)
  end

  # What the model, or the network in front of it, can do with one request.
  REPLIES = {
    "text" => Step.new(
      weight: 40, generate: ->(rng) { {"text" => text(rng, MODEL_TEXT, 1..25), "tokens" => usage(rng), **transport(rng)} },
      perform: ->(reply, step) { reply.answer(step["text"], step["tokens"]) }
    ),
    "tools" => Step.new(
      weight: 30, generate: ->(rng) { {"calls" => tool_calls(rng), "tokens" => usage(rng), **transport(rng)} },
      perform: ->(reply, step) { reply.events(tool_call_events(reply, step["calls"]) + sse(completed(input_tokens: step["tokens"]))) }
    ),
    # The connection ends after the calls, but before the model says it is done.
    "tools-drop" => Step.new(
      weight: 4, generate: ->(rng) { {"calls" => tool_calls(rng)} },
      perform: lambda { |reply, step|
        calls = tool_call_events(reply, step["calls"])
        reply.cut(calls + sse(completed), calls.bytesize)
      }
    ),
    # The connection ends early: at once when "keep" is 0, else partway.
    "drop" => Step.new(weight: 4, generate: ->(rng) { {"text" => "partial", "keep" => [0, 0, 20, 90].sample(random: rng)} },
                       perform: ->(reply, step) { reply.cut(message_response(step["text"]), step["keep"]) }),
    # The model stops talking, and the connection stays open.
    "stall" => Step.new(weight: 8, generate: ->(rng) { {"text" => text(rng, MODEL_TEXT)} },
                        perform: lambda { |reply, step|
                          reply.stall(sse(type: "response.output_text.delta", delta: step["text"]))
                        }),
    "status" => Step.new(weight: 5, generate: ->(rng) { {"code" => [400, 404, 429, 500, 503].sample(random: rng)} },
                         perform: ->(reply, step) { reply.status(step["code"]) }),
    "failed" => Step.new(
      weight: 3, generate: ->(rng) { {"code" => %w[server_error context_length_exceeded].sample(random: rng)} },
      perform: lambda { |reply, step|
        reply.events(sse(type: "response.failed", response: {error: {code: step["code"], message: "planned failure"}}))
      }
    ),
    "incomplete" => Step.new(weight: 4, generate: ->(rng) { {"text" => text(rng, MODEL_TEXT)} },
                             perform: ->(reply, step) { reply.events(incomplete_response(step["text"])) }),
    "garbage" => Step.new(
      weight: 3,
      generate: lambda { |rng|
        {"body" => ["data: {\n\n", "data: []\n\n", "data: null\n\n", "\n\n\n", "data: {\"type\":\"response.completed\"}\n\n",
                    "event: x\ndata:\n\n", "data: {\"type\":\"response.output_item.done\"}\n\n"].sample(random: rng)}
      },
      perform: ->(reply, step) { reply.events(step["body"]) }
    )
  }.freeze

  # A whole session as data: steps of ACTIONS and of REPLIES, each with its "type".
  Scenario = Struct.new(:seed, :actions, :replies, keyword_init: true) do
    def self.generate(seed)
      rng = Random.new(seed)
      new(seed: seed, actions: steps(rng, ACTIONS, rng.rand(5..40)), replies: steps(rng, REPLIES, rng.rand(5..40)))
    end

    def self.steps(rng, kinds, count)
      types = kinds.flat_map { |type, step| [type] * step.weight }
      Array.new(count) do
        type = types.sample(random: rng)
        {"type" => type, **kinds.fetch(type).generate.call(rng)}
      end
    end
    private_class_method :steps

    def self.from_json(text)
      data = JSON.parse(text)
      new(seed: data["seed"], actions: data.fetch("actions"), replies: data.fetch("replies"))
    end

    # One step on each line, so a saved scenario is easy to read and edit.
    def to_json(*)
      lists = {actions: actions, replies: replies}.map do |name, steps|
        "\"#{name}\": [#{steps.map { |step| "\n  #{JSON.generate(step)}" }.join(",")}\n]"
      end
      "{\"seed\": #{JSON.generate(seed)},\n#{lists.join(",\n")}}\n"
    end
  end

  # ----------------------------------------------------------------- sandbox

  def self.now
    Process.clock_gettime(Process::CLOCK_MONOTONIC)
  end

  # Waits until the block returns something, and returns that, or nil after `seconds`.
  def self.wait_until(seconds)
    deadline = now + seconds
    until (result = yield)
      return nil if now > deadline

      sleep 0.02
    end
    result
  end

  # The directories and the environment of one run. The program sees nothing
  # of the real ones: no login, no clipboard, no microphone, no GitHub, no user
  # configuration.
  class Sandbox
    attr_reader :project, :history

    def initialize(directory)
      @directory = directory
      @project = path("project")
      @marker = "MICROCODEX_FUZZ_RUN=#{SecureRandom.uuid}"
      @history = Hash.new { |all, file| all[file] = [] }
      @history_lock = Mutex.new
      %w[bin home home/.codex tmp project].each { |name| FileUtils.mkdir_p(path(name)) }
      credentials = {id_token: "test-id-token", access_token: "test-access-token", refresh_token: "test-refresh-token",
                     account_id: "test-account"}
      File.write(path("home/.codex/auth.json"), JSON.generate(auth_mode: "chatgpt", tokens: credentials), perm: 0o600)
      stand_in("gh", "exit 127")
      %w[pbcopy wl-copy xclip xsel].each { |name| stand_in(name, "exec cat > /dev/null") }
      # The recorders of Linux and macOS, which Ctrl-G starts.
      %w[parec arecord].each { |name| stand_in(name, "printf 'spoken audio'\nexec sleep 60") }
      stand_in("osascript", "for file; do :; done\nread -r _\nprintf 'spoken audio' > \"$file\"")
      File.write(File.join(@project, "notes.txt"), "line one\n")
      system(environment, "git", "init", "--quiet", @project, unsetenv_others: true, exception: true)
    end

    def environment(extra = {})
      name, value = @marker.split("=")
      {"HOME" => path("home"), "CODEX_HOME" => path("home/.codex"), "TMPDIR" => path("tmp"), "SHELL" => "/bin/sh",
       "PATH" => "#{path("bin")}:#{ENV.fetch("PATH")}", "TERM" => "xterm-256color", "LANG" => "C.UTF-8", name => value,
       **ENV.slice("ASAN_OPTIONS", "UBSAN_OPTIONS", "TSAN_OPTIONS"), **extra}
    end

    def conversations
      Dir[path("home/.codex/conversations/*.jsonl")].sort
    end

    def conversation(id)
      path("home/.codex/conversations/#{File.basename(id.to_s)}.jsonl")
    end

    # Reads a conversation file and remembers what it held at this moment.
    def capture(file)
      @history_lock.synchronize do
        content = File.binread(file)
        @history[file] << content unless @history[file].last == content
        content
      end
    rescue Errno::ENOENT
      "".b
    end

    # The copy of the turn that runs, or nothing. It is rewritten all the time,
    # so it has no history.
    def running_turn(file)
      File.binread("#{file}.turn")
    rescue Errno::ENOENT
      "".b
    end

    def temporary_files
      Dir.children(path("tmp"))
    end

    # The processes this run started, found by their environment. Always empty
    # where there is no /proc, as on macOS.
    def processes
      Dir["/proc/[0-9]*/environ"].filter_map do |file|
        next unless File.binread(file).split("\0").include?(@marker)

        pid = file[/\d+/].to_i
        [pid, File.binread("/proc/#{pid}/cmdline").tr("\0", " ").strip]
      rescue SystemCallError
        nil
      end
    end

    # Returns the processes it killed.
    def kill_processes
      processes.each do |pid, _command|
        Process.kill(:KILL, pid)
      rescue Errno::ESRCH
        nil
      end
    end

    private

    def path(name)
      File.join(@directory, name)
    end

    def stand_in(name, script)
      File.write(path("bin/#{name}"), "#!/bin/sh\n#{script}\n", perm: 0o755)
    end
  end

  # ------------------------------------------------------------------- model

  # Sends one planned reply. The perform of each entry in REPLIES gets one.
  class ReplyStream
    attr_reader :number

    def initialize(socket, request, number, step)
      @socket = socket
      @request = request
      @number = number
      @step = step
    end

    # What was asked for: a message, or the compacted conversation.
    def answer(text, tokens)
      events(@request.compaction? ? compaction_response("compaction #{number}") : message_response(text, input_tokens: tokens))
    end

    def events(body)
      sleep @step.fetch("delay_ms", 0) / 1000.0
      if @step["chunked"]
        header("Transfer-Encoding: chunked")
        pieces(body) { |piece| @socket.write("#{piece.bytesize.to_s(16)}\r\n", piece, "\r\n") }
        @socket.write("0\r\n\r\n")
      else
        header("Content-Length: #{body.bytesize}")
        pieces(body) { |piece| @socket.write(piece) }
      end
    end

    def cut(body, keep)
      return if keep.zero?

      header("Content-Length: #{body.bytesize}")
      @socket.write(body.byteslice(0, keep))
    end

    def stall(body)
      header("X-Stall: yes")
      @socket.write(body)
      @socket.read(1) # Returns once the client closes the connection.
    end

    def status(code)
      send_response(@socket, code, "Planned", "application/json", JSON.generate(error: {message: "planned status #{code}"}),
                    "Retry-After: 0\r\n")
    end

    private

    def header(line)
      @socket.write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n#{line}\r\n\r\n")
    end

    def pieces(body)
      size = @step["piece"] || body.bytesize
      0.step(body.bytesize - 1, size) { |start| yield body.b.byteslice(start, size) }
    end
  end

  # A request to the model, with the conversation file and the copy of the
  # running turn as they were at that moment.
  Request = Struct.new(:payload, :saved, :running, keyword_init: true) do
    # The server is asked to compact the conversation.
    def compaction?
      payload["input"].last == {"type" => "compaction_trigger"}
    end

    # The model is asked for a summary instead: tools are offered but forbidden.
    def summary?
      payload["tool_choice"] == "none"
    end

    def turn?
      !compaction? && !summary?
    end

    # Without the item that asks for the compaction or the summary.
    def input
      turn? ? payload["input"] : payload["input"][0...-1]
    end

    def include_text?(text)
      turn? && JSON.generate(input).include?(text)
    end
  end

  # The fake model. It gives each request the next planned reply, and a plain
  # answer when none is left or after recover.
  class ModelServer
    HEALTHY = {"type" => "text", "text" => "Healthy answer", "tokens" => 10}.freeze

    attr_reader :requests, :errors

    def initialize(replies, sandbox)
      @replies = replies
      @sandbox = sandbox
      @requests = []
      @errors = []
      @lock = Mutex.new
      @server = TCPServer.new("127.0.0.1", 0)
      @connections = []
      @acceptor = Thread.new do
        loop do
          socket = @server.accept
          @connections << Thread.new { serve(socket) }
        end
      rescue IOError, Errno::EBADF
        nil # close was called.
      end
    end

    def url
      "http://127.0.0.1:#{@server.addr[1]}"
    end

    # From now on every request gets a plain answer.
    def recover
      @lock.synchronize { @recovered = true }
    end

    def close
      @server.close
      [@acceptor, *@connections].each { |thread| thread.kill.join }
    end

    private

    def serve(socket)
      line, headers, body, payload = read_request(socket)
      if line.start_with?("GET ")
        validate_models_request!(line, headers)
        return send_response(socket, 200, "OK", "application/json", models_response("fuzz"))
      end
      # A recording. Its text goes to the composer, and the program must clean it.
      if line.start_with?("POST /transcribe ")
        return send_response(socket, 200, "OK", "application/json", JSON.generate(text: "spoken #{INJECTION} words"))
      end
      validate_common!(line, headers, payload)
      assert(body.dup.force_encoding("UTF-8").valid_encoding?, "the request body is not valid UTF-8")
      request, number, step = record(payload)
      REPLIES.fetch(step["type"]).perform.call(ReplyStream.new(socket, request, number, step), step)
    rescue SystemCallError, IOError
      nil # The program closed the connection, as an interrupt does.
    rescue StandardError => error
      # A program that is killed can leave half a request behind.
      @lock.synchronize { @errors << error.message } unless error.message.match?(/could not read HTTP|ended early/)
    ensure
      socket.close
    end

    def record(payload)
      file = @sandbox.conversation(payload["prompt_cache_key"])
      # In this order: a turn that ends in between is then in both, not in none.
      running = @sandbox.running_turn(file)
      request = Request.new(payload: payload, saved: @sandbox.capture(file), running: running)
      @lock.synchronize do
        @requests << request
        number = @requests.size
        [request, number, (@replies[number - 1] unless @recovered) || HEALTHY]
      end
    end
  end

  # ---------------------------------------------------------------- terminal

  # One start of the program, from the first byte to the exit. had_turns: a
  # conversation with a turn was saved before it.
  Launch = Struct.new(:arguments, :had_turns, :output, :ended_by, :status, :hung, :terminal_changed, :leftovers,
                      keyword_init: true) do
    LEFT_UI = "\e[?1000l".b # The last thing the UI switches off when it ends.

    # Whether the program had the chance to clean up. A Ctrl-C that comes once
    # it has given the terminal back kills it, like any other program.
    def graceful?
      ended_by != "kill" && !hung && !(closing? && status&.termsig == Signal.list["INT"])
    end

    # The UI is gone, but the program still stops its commands.
    def closing?
      output.include?(LEFT_UI)
    end

    # --continue refuses when no conversation of the directory has a message.
    def nothing_to_continue?
      arguments == ["--continue"] && status&.exitstatus == 1 && output.include?("There is no conversation to continue")
    end

    # Such as "exit 1" or "SIGSEGV".
    def outcome
      status.signaled? ? "SIG#{Signal.signame(status.termsig)}" : "exit #{status.exitstatus}"
    end

    # The end of what it printed after it left the full-screen UI: its error, if
    # it had one. The terminal may show keys typed by then just before it.
    def last_words
      text = output.rpartition(LEFT_UI).last.force_encoding("UTF-8").scrub
      text = text.gsub(/\e(\[[0-9;?]*[A-Za-z]|\(B)|[[:cntrl:]]+/, " ").squeeze(" ").strip
      text[/[A-Z][a-z][\w ']*(:[^:]*)?\z/] || text[-300..] || text
    end

    # The terminal modes that are still on, from the last switch of each.
    def modes_left
      modes = {}
      output.scan(/\e\[\?([0-9;]+)([hl])/n) { |numbers, switch| numbers.split(";").each { |mode| modes[mode] = switch } }
      cursor_hidden = modes.delete("25") == "l"
      modes.select { |_mode, switch| switch == "h" }.keys + (cursor_hidden ? ["hidden cursor"] : [])
    end
  end

  # Runs the program in a pseudo-terminal, like a user who starts it again
  # whenever it ends.
  class TerminalSession
    READY = "\e[?2004h".b # The last thing the UI sets up before it reads keys.
    SIGNALS = {"term" => :TERM, "hup" => :HUP, "kill" => :KILL}.freeze
    FRESH_TERMINAL = PTY.open { |_master, terminal| IO.popen(%w[stty -g], in: terminal, &:read) }.freeze

    # Raised when the program hung or did not start, so there is nothing to go on with.
    class Lost < StandardError; end

    attr_reader :launches

    def initialize(app, sandbox, url, limit)
      @app = app
      @sandbox = sandbox
      @environment = sandbox.environment("MICROCODEX_API_ENDPOINT" => "#{url}/responses", "MICROCODEX_OAUTH_ISSUER" => url)
      @limit = limit
      @launches = []
    end

    def start(continue: true)
      arguments = continue && !@launches.empty? ? ["--continue"] : []
      had_turns = @sandbox.conversations.any? { |file| Conversation.new(@sandbox.capture(file)).turn_count.positive? }
      launch = Launch.new(arguments: arguments, had_turns: had_turns, output: "".b)
      @launches << launch
      @reader, @writer, @pid = PTY.spawn(@environment, @app, *arguments, unsetenv_others: true, chdir: @sandbox.project)
      @reader.winsize = [24, 80]
      @drain = Thread.new(@reader) do |reader|
        loop { launch.output << reader.readpartial(65_536) }
      rescue IOError, Errno::EIO
        nil
      end
      ready = Fuzz.wait_until(@limit) { launch.output.include?(READY) || !running? }
      return finish("kill", hung: true) unless ready
      return if running?
      return start(continue: false) if launch.nothing_to_continue?

      raise Lost
    end

    def write(bytes)
      prepare
      deadline = Fuzz.now + @limit
      rest = bytes.b
      until rest.empty?
        written = @writer.write_nonblock(rest, exception: false)
        if written.is_a?(Integer)
          rest = rest.byteslice(written..)
        else
          @writer.wait_writable(0.1)
          finish("kill", hung: true) if Fuzz.now > deadline
        end
      end
    rescue Errno::EIO
      nil # The program ended while it was written to.
    end

    # Writes the input in the two pieces that Fuzz.split chose.
    def write_split(input, step)
      bytes = input.b
      write(bytes.byteslice(0, step["split"]))
      sleep step["pause_ms"] / 1000.0
      write(bytes.byteslice(step["split"]..) || "")
    end

    def resize(rows, columns)
      prepare
      @writer.winsize = [rows, columns]
    end

    # Waits until the program stops drawing, at most a few seconds: it animates
    # the screen for as long as a turn runs.
    def wait_idle
      size = nil
      Fuzz.wait_until(3) do
        before = size
        size = launches.last.output.bytesize
        sleep 0.12
        size == before
      end
    end

    # Closes a picker, stops a turn that still runs, and empties the input.
    def clear_input
      wait_idle
      ["\e[201~", "\e", "\x03"].each do |keys|
        write(keys)
        sleep 0.05 # An Escape that comes with other keys is part of their sequence.
      end
    end

    # Ends the program in one of the ways of SIGNALS, or with Ctrl-Q for "quit".
    def finish(how, hung: false)
      return unless running?

      Process.kill(SIGNALS.fetch(how), @pid) unless how == "quit"
      ended = Fuzz.wait_until(@limit) do
        # Ctrl-Q inside an unfinished paste is only text, so end that first.
        # Repeated, because the bytes before it can be half a key sequence.
        send_quietly("\e[201~\x11") if how == "quit"
        sleep 0.05
        !running?(how)
      end
      launches.last.hung = true if hung || !ended
      raise Lost if hung
      return if ended

      Process.kill(:KILL, @pid)
      sleep 0.02 while running?(how)
      raise Lost
    end

    private

    # A key can end the program. The user then waits for it and starts it again.
    def prepare
      if running? && launches.last.closing?
        ended = Fuzz.wait_until(@limit) { !running? }
        finish("kill", hung: true) unless ended
      end
      start unless running?
    end

    def running?(ended_by = "itself")
      return false unless @pid

      _, status = Process.wait2(@pid, Process::WNOHANG)
      return true unless status

      @pid = nil
      record_exit(status, ended_by)
      false
    end

    def record_exit(status, ended_by)
      launch = @launches.last
      launch.status = status
      launch.ended_by = ended_by
      @drain.join(1) # A process that is left behind can keep the terminal open.
      # Only Linux keeps the settings once the program has closed the terminal.
      if File.directory?("/proc/self")
        launch.terminal_changed = IO.popen(%w[stty -g], in: @reader, &:read) != FRESH_TERMINAL
      end
      Fuzz.wait_until(launch.graceful? ? 2 : 0) { @sandbox.processes.empty? }
      launch.leftovers = @sandbox.kill_processes
      @sandbox.conversations.each { |file| @sandbox.capture(file) }
      @drain.kill
      [@reader, @writer].each(&:close)
    end

    def send_quietly(bytes)
      @writer.write_nonblock(bytes, exception: false)
    rescue Errno::EIO
      nil
    end
  end

  # ------------------------------------------------------------------ checks

  # A conversation file, read by the rules of docs/reference/conversation-files.md
  # and not by the program's own code.
  class Conversation
    attr_reader :problems

    # running: the copy of a running turn, which then counts as saved.
    def initialize(bytes, running = "")
      @problems = []
      @turns = []
      @checkpoints = []
      @generation = 0
      lines = bytes.lines("\n").select { |line| line.end_with?("\n") }
      @problems << "the file has no complete record" if lines.empty?
      lines.each_with_index { |line, index| add(JSON.parse(line), index) }
      add_running(running.lines("\n").map { |line| JSON.parse(line) })
    rescue JSON::ParserError => error
      @problems << "a record is not JSON: #{error.message[0, 200]}"
    end

    def turn_count
      @turns.size
    end

    def texts
      @turns.map { |turn| JSON.generate(turn["items"]) }
    end

    # The items that the model must get.
    def context
      checkpoint = @checkpoints.last
      return @turns.flat_map { |turn| turn["items"] } unless checkpoint

      kept = @turns.drop(checkpoint["keep_from_turn"] - 1).flat_map { |turn| turn["items"] }
      checkpoint["items"] + kept.drop(checkpoint["skip_items"])
    end

    # Every function call needs exactly one output, somewhere after it.
    def self.unpaired_calls(items)
      open = []
      problems = []
      items.each do |item|
        next unless item.is_a?(Hash)

        case item["type"]
        when "function_call" then open << item["call_id"]
        when "function_call_output"
          problems << "tool output without a call: #{item["call_id"]}" unless open.delete(item["call_id"])
        end
      end
      problems + open.map { |id| "tool call without an output: #{id}" }
    end

    private

    def add(record, index)
      expect(index.zero? == (record["type"] == "conversation"), "misplaced record: #{record["type"]} on line #{index + 1}")
      case record["type"]
      when "conversation" then expect(record["version"] == 1, "wrong version: #{record["version"]}")
      when "turn" then add_turn(record)
      when "checkpoint" then add_checkpoint(record)
      when "model" then expect(!record["model"].to_s.empty?, "a model record names no model")
      when "rewind" then rewind(record["to_turn"])
      else expect(false, "unknown record type: #{record["type"]}")
      end
    end

    def add_turn(record)
      expect(record["number"] == @turns.size + 1, "turn out of order: #{record["number"]} after #{@turns.size}")
      expect(!record["items"].empty?, "empty turn: #{record["number"]}")
      @problems.concat(self.class.unpaired_calls(record["items"]).map { |problem| "#{problem} in turn #{record["number"]}" })
      @turns << record
    end

    def add_checkpoint(record)
      expect(record["generation"] > @generation, "checkpoint generation does not grow: #{record["generation"]} after #{@generation}")
      @generation = record["generation"]
      expect(record["through_turn"] == @turns.size, "checkpoint covers the wrong turns: #{record["through_turn"]} of #{@turns.size}")
      expect(record["keep_from_turn"].between?(1, @turns.size + 1), "checkpoint keeps an invalid turn: #{record["keep_from_turn"]} of #{@turns.size}")
      size = @turns.dig(record["keep_from_turn"] - 1, "items")&.size || 0
      expect(record["skip_items"].between?(0, size), "checkpoint covers more than its turn: #{record["skip_items"]} of #{size}")
      expect(!record["items"].empty?, "a checkpoint has no items")
      @checkpoints << record
    end

    # The copy has a line for each part of the turn, and one for each checkpoint
    # made while it runs. Only the last checkpoint counts.
    def add_running(records)
      checkpoints, parts = records.partition { |record| record["type"] == "checkpoint" }
      return unless parts.any? && parts.first["number"] == @turns.size + 1

      add_turn(parts.first.merge("items" => parts.flat_map { |part| part["items"] }))
      add_checkpoint(checkpoints.last) if checkpoints.any?
    end

    def rewind(turn)
      expect(turn.between?(0, @turns.size), "rewind to a turn that is not saved: #{turn} of #{@turns.size}")
      @turns = @turns.take(turn)
      @checkpoints.reject! { |checkpoint| checkpoint["through_turn"] > turn }
    end

    def expect(condition, problem)
      @problems << problem unless condition
    end
  end

  # Everything the checks may look at. shown: the exit status and output of
  # `microcodex show` for each conversation. probe: what still failed at the end
  # of the session, or nil.
  Run = Struct.new(:launches, :requests, :errors, :history, :shown, :probe, :temporary_files, keyword_init: true) do
    def graceful_launches
      launches.select(&:graceful?)
    end
  end

  # Each check returns the problems it finds: an empty list when the rule holds.
  # A problem is "kind: detail". The kind is the same whenever the same thing
  # goes wrong; what differs from run to run goes in the detail.
  CHECKS = {
    "hang" => lambda { |run|
      run.launches.select(&:hung).map { |launch| "did not start, react or exit in time: launch #{run.launches.index(launch) + 1}, #{launch.ended_by}" }
    },
    "exit" => lambda { |run|
      run.graceful_launches.reject { |launch| launch.status&.success? || launch.nothing_to_continue? }
         .map { |launch| "#{launch.outcome}#{launch.status.signaled? ? ":" : ","} #{launch.last_words}" }
    },
    "terminal" => lambda { |run|
      run.graceful_launches.flat_map do |launch|
        problems = launch.modes_left.map { |mode| "terminal mode left on: #{mode} after #{launch.ended_by}" }
        launch.terminal_changed ? problems + ["terminal settings not restored: after #{launch.ended_by}"] : problems
      end
    },
    "leftovers" => lambda { |run|
      processes = run.graceful_launches.flat_map(&:leftovers).map { |_pid, command| "process left running: #{command}" }
      # A killed program cannot clean up, so its files are no problem.
      run.launches.all?(&:graceful?) ? processes + run.temporary_files.map { |file| "file left in TMPDIR: #{file}" } : processes
    },
    "injection" => lambda { |run|
      run.launches.select { |launch| launch.output.include?(INJECTION.chop.b) }
         .map { "a control sequence from the model or a tool reached the terminal" }
    },
    "request" => lambda { |run|
      run.errors + run.requests.flat_map { |request| Conversation.unpaired_calls(request.input) }
    },
    # What the model gets is what the files say. Only a compaction may cover less
    # or more: it can leave out the newest message and the newest tool outputs,
    # and it can start before the last outputs are saved.
    "context" => lambda { |run|
      run.requests.each_with_index.filter_map do |request, index|
        saved = Conversation.new(request.saved, request.running).context
        sent = request.input
        size = request.turn? ? [saved.size, sent.size].max : [saved.size, sent.size].min
        position = (0...size).find do |item|
          saved[item] != sent[item] && (request.turn? || !sent[item]["output"].to_s.end_with?("context and was removed"))
        end
        next unless position

        "the model gets something else than what is saved: request #{index + 1}, item #{position + 1}, " \
          "saved #{saved[position].inspect[0, 200]}, sent #{sent[position].inspect[0, 200]}"
      end
    },
    "conversation" => lambda { |run|
      run.history.flat_map { |file, versions| Conversation.new(versions.last).problems.map { |problem| "#{problem} of #{File.basename(file)}" } } +
        run.shown.reject { |_file, (status, _output)| status.success? }
           .map { |file, (_status, output)| "show fails: #{output[0, 300].strip} for #{File.basename(file)}" }
    },
    "append-only" => lambda { |run|
      run.history.flat_map do |file, versions|
        versions.each_cons(2).reject { |older, newer| newer.start_with?(older[0..(older.rindex("\n") || -1)]) }
                .map { "a saved record was changed or removed: #{File.basename(file)}" }
      end
    },
    "continue" => lambda { |run|
      run.launches.select { |launch| launch.nothing_to_continue? && launch.had_turns }
         .map { "--continue found no conversation although one was saved" }
    },
    "probe" => ->(run) { [run.probe].compact }
  }.freeze

  # ------------------------------------------------------------------ runner

  # check: the name in CHECKS. message: a problem it found.
  Failure = Struct.new(:check, :message) do
    # Two runs failed the same way when this is equal.
    def kind
      [check, message[/\A[^:]*/]]
    end
  end

  Result = Struct.new(:scenario, :run, :failures, keyword_init: true) do
    def failed?(kind = nil)
      kind ? failures.any? { |failure| failure.kind == kind } : !failures.empty?
    end

    def kind
      failures.first.kind
    end
  end

  # Runs one scenario in a sandbox of its own, and judges it.
  class Runner
    # limit: how many seconds the program may take to start, react or quit.
    def initialize(app:, limit: 20)
      @app = app
      @limit = limit
    end

    def run(scenario)
      Dir.mktmpdir("microcodex-fuzz.") do |directory|
        # The program reports real paths, and TMPDIR is a link on macOS.
        sandbox = Sandbox.new(File.realpath(directory))
        server = ModelServer.new(scenario.replies, sandbox)
        session = TerminalSession.new(@app, sandbox, server.url, @limit)
        begin
          probe = play(scenario, session, server, sandbox)
          judge(scenario, record(session, server, sandbox, probe))
        ensure
          sandbox.kill_processes
          server.close
        end
      end
    end

    private

    def play(scenario, session, server, sandbox)
      session.start
      scenario.actions.each { |step| ACTIONS.fetch(step["type"]).perform.call(session, step) }
      probe = probe(session, server, sandbox)
      session.finish("quit")
      probe
    rescue TerminalSession::Lost
      nil # The launch says what went wrong.
    end

    # Whatever happened before, a message must still reach the model, and its
    # turn must be saved.
    def probe(session, server, sandbox)
      server.recover
      session.resize(24, 80)
      text = "fuzz-probe-message"
      sent = Fuzz.wait_until(@limit) do
        session.clear_input
        session.write("#{text}\r")
        Fuzz.wait_until(2) { server.requests.any? { |request| request.include_text?(text) } }
      end
      return "a new message did not reach the model" unless sent

      saved = Fuzz.wait_until(@limit) do
        sandbox.conversations.any? { |file| Conversation.new(sandbox.capture(file)).texts.any? { |turn| turn.include?(text) } }
      end
      "the turn of a new message was not saved" unless saved
    end

    def record(session, server, sandbox, probe)
      shown = sandbox.conversations.to_h do |file|
        output = IO.popen([sandbox.environment, @app, "show", File.basename(file, ".jsonl"),
                           {unsetenv_others: true, chdir: sandbox.project, err: %i[child out]}], &:read)
        [file, [Process.last_status, output]]
      end
      Run.new(launches: session.launches, requests: server.requests, errors: server.errors, history: sandbox.history,
              shown: shown, probe: probe, temporary_files: sandbox.temporary_files)
    end

    def judge(scenario, run)
      failures = CHECKS.flat_map { |name, check| check.call(run).uniq.map { |message| Failure.new(name, message) } }
      Result.new(scenario: scenario, run: run, failures: failures)
    end
  end

  # ---------------------------------------------------------------- shrinker

  # Removes steps while the scenario still fails the same way, in ever smaller
  # blocks.
  class Shrinker
    def initialize(runner, seconds:)
      @runner = runner
      @seconds = seconds
    end

    # tries: how often a candidate may run before it counts as passing. More
    # than 1 is for failures that depend on timing.
    def shrink(result, tries: 1)
      kind = result.kind
      deadline = Fuzz.now + @seconds
      %i[actions replies].each do |list|
        size = result.scenario[list].size
        while size.positive?
          start = 0
          while start < result.scenario[list].size && Fuzz.now < deadline
            candidate = without(result.scenario, list, start, size)
            smaller = tries.times.lazy.map { @runner.run(candidate) }.find { |attempt| attempt.failed?(kind) }
            smaller ? result = smaller : start += size
          end
          size /= 2
        end
      end
      result
    end

    private

    def without(scenario, list, start, size)
      steps = scenario[list].dup
      steps.slice!(start, size)
      scenario.dup.tap { |smaller| smaller[list] = steps }
    end
  end

  # ---------------------------------------------------------------- campaign

  # Writes what is needed to understand and repeat a failure.
  class Report
    def initialize(directory, app)
      @directory = directory
      @app = app
    end

    def save(result, times_failed, times_run)
      directory = File.join(@directory, "#{result.kind.first}-#{result.scenario.seed}")
      FileUtils.rm_rf(directory)
      FileUtils.mkdir_p(directory)
      scenario = File.join(directory, "scenario.json")
      File.write(scenario, result.scenario.to_json)
      result.run.launches.each_with_index { |launch, index| File.binwrite(File.join(directory, "terminal-#{index + 1}.log"), launch.output) }
      result.run.history.each { |file, versions| File.binwrite(File.join(directory, File.basename(file)), versions.last) }
      File.write(File.join(directory, "requests.jsonl"), result.run.requests.map { |request| "#{JSON.generate(request.payload)}\n" }.join)
      text = [*result.failures.map { |failure| "#{failure.check}: #{failure.message}" },
              "failed in #{times_failed} of #{times_run} runs; " \
              "#{result.scenario.actions.size} actions, #{result.scenario.replies.size} replies",
              "replay: ruby tests/fuzz.rb --app #{@app} --replay #{scenario}"].join("\n")
      File.write(File.join(directory, "report.txt"), "#{text}\n")
      text
    end
  end

  # Runs the scenarios of consecutive seeds on several threads, until `runs`
  # are done or `seconds` are over. A session mostly waits, so several fit on
  # one processor.
  class Campaign
    CONFIRMATIONS = 3

    def initialize(runner, shrinker, report, jobs:)
      @runner = runner
      @shrinker = shrinker
      @report = report
      @jobs = jobs
      @lock = Mutex.new
      @failed_seeds = Hash.new { |all, kind| all[kind] = [] }
    end

    # Returns the seeds that failed, by the kind of failure.
    def run(first_seed, runs:, seconds:)
      deadline = seconds && (Fuzz.now + seconds)
      count = 0
      workers = Array.new(@jobs) do
        Thread.new do
          loop do
            seed = @lock.synchronize do
              break if (runs && count >= runs) || (deadline && Fuzz.now > deadline)

              count += 1
              first_seed + count - 1
            end
            break unless seed

            result = @runner.run(Scenario.generate(seed))
            investigate(result) if result.failed?
          end
        end
      end
      workers.each(&:join)
      puts "#{count} sessions from seed #{first_seed}, #{@failed_seeds.values.flatten.uniq.size} failed"
      @failed_seeds
    end

    private

    # The first failure of each kind is repeated, made smaller and saved. The
    # others are most likely the same bug, so only their seeds are printed.
    def investigate(result)
      kind = result.kind
      seed = result.scenario.seed
      first = @lock.synchronize { (@failed_seeds[kind] << seed).size == 1 }
      return say("seed #{seed}: #{kind.join(": ")} (again)") unless first

      say("seed #{seed}: #{kind.join(": ")}")
      again = Array.new(CONFIRMATIONS) { @runner.run(result.scenario) }.count { |repeat| repeat.failed?(kind) }
      result = @shrinker.shrink(result, tries: again == CONFIRMATIONS ? 1 : CONFIRMATIONS) if @shrinker
      say(@report.save(result, again + 1, CONFIRMATIONS + 1))
    end

    def say(text)
      @lock.synchronize { puts text }
    end
  end

  def self.main(arguments)
    options = {app: File.expand_path("../build/microcodex", __dir__), jobs: 4 * Etc.nprocessors, limit: 20, shrink: 120,
               output: File.expand_path("../build/fuzz", __dir__), times: 1}
    OptionParser.new do |parser|
      parser.banner = "usage: fuzz.rb [options]"
      parser.on("--app PATH", "Program to test (default: build/microcodex)") { |path| options[:app] = File.expand_path(path) }
      parser.on("--seed N", Integer, "First seed (default: random)") { |seed| options[:seed] = seed }
      parser.on("--runs N", Integer, "Stop after N sessions") { |runs| options[:runs] = runs }
      parser.on("--seconds N", Integer, "Stop after N seconds (default: 60)") { |seconds| options[:seconds] = seconds }
      parser.on("--jobs N", Integer, "Sessions at the same time (default: 4 per processor)") { |jobs| options[:jobs] = jobs }
      parser.on("--limit N", Integer, "Seconds the program may take to react (default: 20)") { |limit| options[:limit] = limit }
      parser.on("--shrink N", Integer, "Seconds to make a failure smaller, or 0 (default: 120)") { |shrink| options[:shrink] = shrink }
      parser.on("--output DIR", "Where failures are saved (default: build/fuzz)") { |path| options[:output] = File.expand_path(path) }
      parser.on("--replay FILE", "Run a saved scenario instead") { |file| options[:replay] = file }
      parser.on("--times N", Integer, "How often to replay it (default: 1)") { |times| options[:times] = times }
      parser.on("--print", "Print the scenario of --seed and exit") { options[:print] = true }
    end.parse!(arguments)
    abort "fuzz.rb: unexpected argument #{arguments.first}" unless arguments.empty?

    seed = options[:seed] || SecureRandom.random_number(1 << 32)
    if options[:print]
      puts Scenario.generate(seed).to_json
      return true
    end
    abort "fuzz.rb: #{options[:app]} is not an executable; run make first" unless File.executable?(options[:app])

    runner = Runner.new(app: options[:app], limit: options[:limit])
    return replay(runner, options[:replay], options[:times]) if options[:replay]

    options[:seconds] ||= 60 unless options[:runs]
    shrinker = Shrinker.new(runner, seconds: options[:shrink]) if options[:shrink].positive?
    campaign = Campaign.new(runner, shrinker, Report.new(options[:output], options[:app]), jobs: options[:jobs])
    campaign.run(seed, runs: options[:runs], seconds: options[:seconds]).empty?
  end

  def self.replay(runner, file, times)
    scenario = Scenario.from_json(File.read(file))
    failed = Array.new(times) { runner.run(scenario) }.select(&:failed?)
    puts(failed.flat_map { |result| result.failures.map { |failure| "#{failure.check}: #{failure.message}" } }.uniq)
    puts "failed in #{failed.size} of #{times} runs"
    failed.empty?
  end
end

exit(Fuzz.main(ARGV)) if $PROGRAM_NAME == __FILE__
