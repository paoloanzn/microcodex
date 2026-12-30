#!/usr/bin/env ruby
# frozen_string_literal: true

# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0

require "fileutils"
require "json"
require "socket"
require "timeout"

MAX_REQUEST_BYTES = 1024 * 1024
REQUEST_TIMEOUT = 10

def assert(condition, message)
  raise message unless condition
end

def read_request(socket)
  headers = socket.gets("\r\n\r\n", MAX_REQUEST_BYTES)
  raise "could not read HTTP headers" unless headers&.end_with?("\r\n\r\n")

  request_line, *header_lines = headers.split("\r\n")
  header_map = header_lines.filter_map do |line|
    name, value = line.split(":", 2)
    [name.downcase, value.strip] if value
  end.to_h
  length = Integer(header_map.fetch("content-length", "0"), 10)
  raise "request body is too large" if length > MAX_REQUEST_BYTES

  body = socket.read(length)
  raise "request body ended early" unless body&.bytesize == length

  payload = JSON.parse(body) if headers.downcase.include?("json") && !body.empty?
  [request_line, header_map, body, payload]
end

# Refuses the saved token, renews it, and then transcribes the recording once.
def dictation_response(request_line, headers, body)
  if request_line == "POST /oauth/token HTTP/1.1"
    return [200, "OK", "application/json", JSON.generate(access_token: "renewed", refresh_token: "test-refresh-token")]
  end
  assert(request_line == "POST /transcribe HTTP/1.1", "unexpected request #{request_line}")
  return [401, "Unauthorized", "application/json", "{}"] if headers["authorization"] == "Bearer test-access-token"

  assert(headers["authorization"] == "Bearer renewed", "the recording was sent without the renewed token")
  assert(headers["chatgpt-account-id"] == "test-account", "the recording was sent without the account ID")
  boundary = headers["content-type"][/\Amultipart\/form-data; boundary=(.+)\z/, 1]
  part, audio = body.split("\r\n\r\n", 2)
  extension, type = RUBY_PLATFORM.include?("darwin") ? %w[m4a audio/mp4] : %w[wav audio/wav]
  assert(part == "--#{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.#{extension}\"\r\n" \
                 "Content-Type: #{type}", "wrong form field: #{part}")
  expected = "spoken audio".b
  if extension == "wav"
    expected = ["RIFF", expected.bytesize + 36, "WAVEfmt ", 16, 1, 1, 16_000, 32_000, 2, 16, "data", expected.bytesize]
               .pack("a4Va8VvvVVvva4V") + expected
  end
  assert(audio == "#{expected}\r\n--#{boundary}--\r\n".b, "wrong recording: #{audio.inspect}")
  [200, "OK", "application/json", JSON.generate(text: " Hello from speech\n")]
end

def validate_models_request!(request_line, headers)
  assert(request_line == "GET /models?client_version=0.177.0 HTTP/1.1",
         "request did not GET the models endpoint")
  assert(headers["authorization"] == "Bearer test-access-token",
         "models request did not send the isolated access token")
  assert(headers["chatgpt-account-id"] == "test-account",
         "models request did not send the account ID")
  assert(headers["accept"] == "application/json",
         "models request did not ask for JSON")
end

def validate_common!(request_line, headers, payload)
  assert(request_line == "POST /responses HTTP/1.1", "request did not POST /responses")
  assert(headers["authorization"] == "Bearer test-access-token",
         "request did not send the isolated access token")
  assert(headers["chatgpt-account-id"] == "test-account",
         "request did not send the account ID")
  assert(headers["accept"] == "text/event-stream",
         "request did not ask for an event stream")
  assert(payload["stream"] == true, "request did not enable streaming")
  assert(headers["x-codex-beta-features"] == "remote_compaction_v2", "request did not enable server compaction")
end

def validate_coding_tools!(payload)
  tool_names = payload.fetch("tools").map { |tool| tool["name"] }
  assert((%w[read write edit bash] - tool_names).empty?,
         "request did not advertise the coding tools")
end

# The slash-commands UI test answers these: option 2 of the first question by
# its number, then Linux and macOS and a typed "BSD" for the second.
QUESTIONS = {
  question_1: "Which storage should the cache use?", header_1: "Storage",
  options_1: "SQLite: One file\nFlat JSON files: No dependency",
  question_2: "Which platforms must it support?", header_2: "Platforms", multi_select_2: true,
  options_2: "- Linux: x86_64 and arm64\n- macOS: arm64\n- Windows: x86_64"
}.freeze
QUESTION_ANSWERS = "My answers to your questions:\n" \
                   "- Which storage should the cache use? Flat JSON files\n" \
                   "- Which platforms must it support? Linux, macOS, BSD"
# Asked again after the answers; the test dismisses it. The first description
# is too long for the 100-column test terminal, so its end shows only if it wraps.
DISMISSED_QUESTIONS = {
  question_1: "Anything else?", header_1: "Again",
  options_1: "Yes: Keep going with the next step of the plan and read each file it touches " \
             "before changing any of it, then report back\nNo: Stop"
}.freeze

def question_call_response(call_id, questions)
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: call_id, name: "ask_user_question",
            arguments: JSON.generate(questions)}},
    completed
  )
end

def input_text(payload)
  payload.dig("input", 0, "content", 0, "text")
end

# Requests 0, 2 and 4 come from the parent, 1 and 3 from its sub-agent: first
# a new one, then the same one resumed for a follow-up.
SUB_AGENT_STATE = {}

def bash_calls_response(*arguments)
  calls = arguments.each_with_index.map do |call, index|
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_#{index}", name: "bash", arguments: JSON.generate(call)}}
  end
  sse(*calls, completed)
end

# Request 0 starts three background commands next to a foreground one. Request
# 2 comes from the first command's end and request 3 from the user's /ps.
BACKGROUND_COMMANDS = ["until [ -e go ]; do sleep 0.02; done; echo went",
                       "echo $$ > plain.pid; exec sleep 61",
                       "trap '' TERM; echo $$ > stubborn.pid; while :; do sleep 0.02; done"].freeze
BACKGROUND_STARTED = []

def validate_background!(request_number, payload)
  case request_number
  when 1
    outputs = payload.fetch("input").select { |item| item["type"] == "function_call_output" }
                     .map { |item| JSON.parse(item.fetch("output")) }
    assert(outputs.last["stdout"] == "foreground", "the foreground command did not finish on its own")
    BACKGROUND_STARTED.replace(outputs.first(3))
  when 2
    started = BACKGROUND_STARTED[0]
    assert(last_user_text(payload) == "<background_command>\nProcess #{started["pid"]} ended with exit code 0: " \
                                      "#{BACKGROUND_COMMANDS[0]}\nOutput: #{started["output_file"]}\n</background_command>",
           "the end of a command was reported as #{last_user_text(payload).inspect}")
    assert(File.read(started["output_file"]) == "went\n", "the output file did not receive the output")
  when 3
    assert(last_user_text(payload).include?("Process #{BACKGROUND_STARTED[1]["pid"]} was stopped by the user with " \
                                            "exit code 143: #{BACKGROUND_COMMANDS[1]}\n"),
           "/ps stop was reported as #{last_user_text(payload).inspect}")
  end
end

def tool_names(payload)
  payload.fetch("tools").map { |tool| tool["name"] }
end

# A compaction request must repeat the start of a normal one, so that the
# server can reuse the prompt it cached. Only its last item differs, and the
# tool_choice of one that asks for a summary.
PROMPT_START = {}

def prompt_start(payload)
  payload.slice("model", "instructions", "tools", "parallel_tool_calls", "reasoning", "prompt_cache_key")
end

def validate_summary!(payload)
  validate_coding_tools!(payload)
  assert(last_user_text(payload).start_with?("Summarize the conversation so far"), "no summary was requested")
  assert(payload["tool_choice"] == "none", "the summary request allowed tool calls")
  validate_same_prompt!(payload)
end

def validate_compaction!(payload)
  assert(payload.fetch("input").last == {"type" => "compaction_trigger"}, "no compaction was requested")
  validate_same_prompt!(payload)
end

def validate_same_prompt!(payload)
  assert(payload["parallel_tool_calls"] == true, "a request did not allow parallel tool calls")
  assert(prompt_start(payload) == (PROMPT_START[:first] ||= prompt_start(payload)), "the cached prompt changed")
end

# What each request of these scenarios must have as its input, and its answer.
# Compaction in the background runs next to the turn, so the order is free. A
# compacted context starts at 250,000 tokens and in the background at 204,000.
COMPACTION_STEPS = {
  # The running turn is compacted, and again in the background.
  "compaction-turn" => {
    "Long task" => [:call, 250_000],
    "Long task,call,output,trigger" => [:compaction, "A"],
    "Long task,A" => [:call, 210_000],
    "Long task,A,call,output,trigger" => [:compaction, "B"],
    "Long task,A,call,output" => [:call, 250_000],
    "Long task,B,call,output" => [:message, "Done"]
  },
  # Each output is estimated at 20,000 tokens until the server has counted it. The
  # test compacts at 40,000, which only the last output reaches.
  "compaction-count" => {
    "Count" => [:large_call, 10],
    "Count,call,output" => [:large_call, 1_000],
    "Count,call,output,call,output" => [:large_call, 25_000],
    "Count,call,output,call,output,call,output,trigger" => [:compaction, "A"],
    "Count,A" => [:message, "Counted"]
  },
  "compaction-recovered" => {
    "Long task,B,call,output,Done,<turn_aborted>,Go on" => [:message, "Went on"]
  },
  "compaction-summary" => {
    "<conversation_summary>,Go on" => [:message, "Resumed from the summary"]
  },
  "compaction-overflow" => {
    "Big output" => [:large_call, 10],
    "Big output,call,output" => [:error, "Your input exceeds the context window of this model"],
    "Big output,call,removed,trigger" => [:compaction, "A"],
    "Big output,A" => [:message, "It fits"]
  },
  # "Second" gets one of its two answers, depending on when B arrives. Either
  # way it fails, like "Third", and both must leave the context they began with.
  "compaction-serve" => {
    "First" => [:message, "One", 210_000],
    "First,One,trigger" => [:compaction, "B"],
    "First,One,Second" => [:call, 250_000],
    "First,B,Second" => [:error, "refused"],
    "First,B,Second,call,output" => [:error, "refused"],
    "First,B,Third" => [:call, 250_000],
    "First,B,Third,call,output,trigger" => [:compaction, "C"],
    "First,Third,C" => [:error, "refused again"],
    "First,B,Fourth" => [:message, "Four"]
  }
}.freeze

def compaction_shape(payload)
  payload.fetch("input").map do |item|
    case item["type"]
    when "message" then item.dig("content", 0, "text").lines.first.chomp
    when "function_call_output" then item["output"].include?("was removed") ? "removed" : "output"
    else item["encrypted_content"] || item["type"].sub("compaction_", "").sub("function_", "")
    end
  end.join(",")
end

def compaction_response(encrypted_content)
  sse({type: "response.output_item.done", item: {type: "compaction", encrypted_content: encrypted_content}}, completed)
end

def compaction_step_response(scenario, payload)
  kind, value, tokens = COMPACTION_STEPS.fetch(scenario).fetch(compaction_shape(payload))
  return [400, "Bad Request", "application/json", JSON.generate(error: {message: value})] if kind == :error

  command = kind == :call ? "true" : "head -c 60000 /dev/zero | tr '\\0' x"
  body = case kind
         when :message then message_response(value, input_tokens: tokens || 10)
         when :compaction then compaction_response(value)
         else
           sse({type: "response.output_item.done",
                item: {type: "function_call", call_id: "call_step", name: "bash",
                       arguments: JSON.generate(command: command)}}, completed(input_tokens: value))
         end
  [200, "OK", "text/event-stream", body, "x-codex-turn-state: sticky\r\n"]
end

# The content of an item, with the bytes of each image in place of its part, and
# without the directory of its file, which differs in each run.
def content_with_images(content)
  content.map do |part|
    if part["type"] == "input_text"
      next part.fetch("text").gsub(%r{path="/[^"]*/}, 'path="').sub(/microcodex-image\.\w+/, "clipboard")
    end

    assert(part["type"] == "input_image" && part["detail"] == "high", "wrong image part: #{part.keys}")
    type, data = part.fetch("image_url").match(%r{\Adata:image/(\w+);base64,(.+)\z}m)&.captures
    [type.to_sym, data.unpack1("m0")]
  end
end

def last_user_content(payload)
  content_with_images(payload.fetch("input").select { |item| item["role"] == "user" }.last.fetch("content"))
end

IMAGE_REFUSAL = "The image data you provided does not represent a valid image"

# The model reads a small and a large image. The server refuses them, so they
# are sent again as text, also when the conversation is continued.
def validate_image_read!(request_number, payload)
  return if request_number.zero?

  outputs = payload.fetch("input").select { |item| item["type"] == "function_call_output" }
                   .map { |item| content_with_images(item.fetch("output")) }
  images = [[:gif, "GIF89a small"], [:jpeg, "\xFF\xD8\xFFshrunk".b]]
  images = ["[The server refused this image]"] * 2 if request_number > 1
  assert(outputs == [["The image at small.gif", images[0]], ["The image at large.png", images[1]]],
         "request #{request_number} had the outputs #{outputs}")
end

def image_reads_response
  calls = %w[small.gif large.png].map do |path|
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_#{path}", name: "read",
            arguments: JSON.generate(path: path, offset: 0, limit: 4096)}}
  end
  sse(*calls, completed)
end

def last_user_text(payload)
  payload.fetch("input").select { |item| item["type"] == "message" && item["role"] == "user" }
         .last&.dig("content", 0, "text")
end

def sub_agent_output(payload)
  output = payload.fetch("input").select { |item| item["type"] == "function_call_output" }.last
  JSON.parse(output.fetch("output"))
end

def validate_sub_agent!(request_number, payload)
  validate_coding_tools!(payload)
  # The parent runs with --model gpt-6.2-astra --effort low, which are not the defaults.
  assert(payload["model"] == "gpt-6.2-astra", "sub-agent request #{request_number} did not use the parent's model")
  case request_number
  when 0
    assert(tool_names(payload).include?("agent"), "parent request did not advertise the agent tool")
    assert(input_text(payload) == "Ask a sub-agent for the answer", "parent did not receive the prompt")
    assert(payload.dig("reasoning", "effort") == "low", "parent did not use its --effort")
  when 1
    assert(!tool_names(payload).include?("agent"), "sub-agent was offered the agent tool")
    assert(input_text(payload) == "Find the answer", "sub-agent did not receive its task")
    assert(payload.dig("reasoning", "effort") == "low", "sub-agent did not default to the parent's effort")
  when 2
    result = sub_agent_output(payload)
    assert(result["agent_id"].is_a?(String) && result["agent_id"].match?(/\A[0-9a-f-]{36}\z/),
           "sub-agent result did not carry its conversation ID")
    assert(result["answer"] == "The answer is 42" && result["exit_code"].zero?,
           "sub-agent result did not carry its answer")
    SUB_AGENT_STATE[:agent_id] = result["agent_id"]
  when 3
    assert(!tool_names(payload).include?("agent"), "resumed sub-agent was offered the agent tool")
    assert(input_text(payload) == "Find the answer", "resumed sub-agent lost its conversation")
    assert(last_user_text(payload) == "Double it", "resumed sub-agent did not receive the follow-up")
    assert(payload.dig("reasoning", "effort") == "high", "follow-up effort was not passed to the sub-agent")
  when 4
    result = sub_agent_output(payload)
    assert(result == {"agent_id" => SUB_AGENT_STATE[:agent_id], "answer" => "Doubled: 84", "exit_code" => 0},
           "follow-up result did not come from the same sub-agent")
  end
end

def sub_agent_call_response(arguments)
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_agent", name: "agent",
            arguments: JSON.generate(arguments)}},
    completed
  )
end

def sub_agent_response(request_number)
  case request_number
  when 0 then sub_agent_call_response(task: "Find the answer")
  when 1 then message_response("The answer is 42")
  when 2 then sub_agent_call_response(agent_id: SUB_AGENT_STATE.fetch(:agent_id), task: "Double it", effort: "high")
  when 3 then message_response("Doubled: 84")
  else message_response("The sub-agent says 84")
  end
end

# The command records its shell's PID and runs long enough to be interrupted.
def long_command_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_long", name: "bash",
            arguments: JSON.generate(command: "printf '%s' \"$$\" > command.pid; sleep 30")}},
    completed
  )
end

def validate_scenario!(scenario, request_number, payload)
  case scenario
  when "hook-free-prompt"
    assert(input_text(payload) == "/hooks", "unregistered slash commands must remain ordinary prompts")
  when "hook-free-read"
    if request_number.positive?
      result = payload.fetch("input").find { |item| item["type"] == "function_call_output" }
      assert(result && result["call_id"] == "large_read" && result["output"].include?("std::bad_alloc"),
             "a failed read must reach the next model request")
    end
  when "hook-spill"
    preview = payload.fetch("input").last.dig("content", 0, "text")
    path = preview[/\[Full hook output: (.+)\]/, 1]
    assert(path && File.read(path) == "a-long-message-from-the-prompt-hook", "lost full hook output")
    assert((File.stat(path).mode & 0o077).zero?, "hook output is accessible to other users")
  when "hook-safety"
    if request_number.positive?
      result = payload.fetch("input").find { |item| item["type"] == "function_call_output" }
      assert(result && result["output"].include?("command denied"), "rewrite bypassed the safety guard")
    end
  when "hooks", "hook-deny", "hook-timeout"
    input = payload.fetch("input")
    contexts = input.filter_map { |item| item.dig("content", 0, "text") if item["role"] == "developer" }
    assert(contexts.take(2) == ["startup context", "prompt context"], "missing hook context: #{contexts}")
    if request_number.positive?
      output = input.find { |item| item["type"] == "function_call_output" }
      expected = {"hooks" => "withheld", "hook-deny" => "Error: no writes",
                  "hook-timeout" => "Error: PreToolUse hook failed: Command timed out"}.fetch(scenario)
      assert(output && output["call_id"] == "call_write" && output["output"] == expected, "wrong tool result: #{output}")
      assert(contexts.include?("reviewed"), "missing post-tool context") if scenario == "hooks"
    end
    if request_number == 2
      assert(input.last.dig("content", 0, "text") == "double check", "missing Stop feedback")
    end
  when "sub-agent"
    validate_sub_agent!(request_number, payload)
  when "context-window"
    # Requests 0 and 3 come from the parent, 1 and 2 from its sub-agent.
    if request_number == 2
      assert(sub_agent_output(payload)["stdout"] == "600000", "/context did not set the sub-agent's context window")
    end
  when "sub-agent-interrupt"
    validate_coding_tools!(payload)
    assert(tool_names(payload).include?("agent") == request_number.zero?,
           "only the parent request should advertise the agent tool")
  when "text"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "medium",
           "default reasoning effort was not sent as medium")
    assert(payload["model"] == "test-model", "CLI model option was not sent")
    assert(input_text(payload) == "Say hello from two arguments",
           "CLI prompt arguments were not joined and sent")
    instructions = payload.fetch("instructions")
    assert(instructions.include?("You are MicroCodex, an agent based on GPT-6"),
           "upgraded coding-agent prompt was not sent")
    assert(!instructions.include?("### Formatting rules"),
           "trimmed formatting-rules section is still present")
    assert(instructions.include?("- test-skill: Test shared Codex skill discovery."),
           "shared Codex skill metadata was not added to the prompt")
    assert(instructions.include?("/skills/test-skill/SKILL.md"),
           "shared Codex skill path was not added to the prompt")
  when "default-model"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "medium",
           "default-model request did not send the default effort")
    assert(payload["model"] == "gpt-6.3-astra", "default GPT-6.3 model was not sent")
    assert(input_text(payload) == "Say hello with the default model",
           "CLI prompt arguments were not joined and sent")
  when "effort"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "high",
           "CLI --effort was not sent as reasoning.effort")
    assert(input_text(payload) == "Say hello with high effort",
           "CLI prompt arguments were not joined and sent")
  when "effort-env"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "low",
           "MICROCODEX_EFFORT was not sent as reasoning.effort")
    assert(input_text(payload) == "Say hello with env effort",
           "CLI prompt arguments were not joined and sent")
  when "fast", "standard-speed"
    validate_coding_tools!(payload)
    assert(payload["service_tier"] == (scenario == "fast" ? "priority" : nil),
           "service_tier was #{payload["service_tier"].inspect}")
    assert(input_text(payload) == "Say hello", "CLI prompt arguments were not joined and sent")
  when "fast-serve"
    # Each turn asks a sub-agent: its request is the second of three.
    assert(payload["service_tier"] == (request_number < 3 ? nil : "priority"),
           "request #{request_number} had the service_tier #{payload["service_tier"].inspect}")
    assert(tool_names(payload).include?("agent") == (request_number % 3 != 1),
           "request #{request_number} did not come from the expected agent")
  when "effort-persistent"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "disabled",
           "--effort persistent was not normalized to the Responses API 'disabled' value")
    assert(input_text(payload) == "Say hello with persistent effort",
           "CLI prompt arguments were not joined and sent")
  when "effort-ultra"
    validate_coding_tools!(payload)
    assert(payload.dig("reasoning", "effort") == "max",
           "--effort ultra was not resolved to the model wire top 'max'")
    assert(input_text(payload) == "Say hello with ultra effort",
           "CLI prompt arguments were not joined and sent")
  when "agents-md"
    validate_coding_tools!(payload)
    input = payload.fetch("input")
    assert(input.length == 2, "global AGENTS.md request did not have two input items")
    assert(input[0]["role"] == "user", "global AGENTS.md was not sent as a user message")
    assert(input_text(payload) ==
             "# AGENTS.md instructions\n\n<INSTRUCTIONS>\nAnswer tersely.\n</INSTRUCTIONS>",
           "global AGENTS.md was not trimmed and wrapped")
    assert(input[1].dig("content", 0, "text") == "Follow the global instructions",
           "the prompt did not follow the global AGENTS.md")
  when "agents-md-override"
    validate_coding_tools!(payload)
    header = "# AGENTS.md instructions\n\n<INSTRUCTIONS>\n"
    footer = "\n</INSTRUCTIONS>"
    text = input_text(payload)
    assert(text.start_with?("#{header}Override rule.\n"), "AGENTS.override.md was not preferred")
    kept, note = text.delete_prefix(header).delete_suffix(footer).split("\n<truncated>", 2)
    assert(kept.bytesize == 32 * 1024 && kept.end_with?("x"), "AGENTS.override.md was not cut at 32 KiB")
    assert(%r{\AOnly the first 32768 of 40000 bytes of /\S+/AGENTS\.override\.md were loaded\.</truncated>\z}
             .match?(note.to_s), "the cut AGENTS.override.md has no truncation note")
  when "agents-md-project"
    text = input_text(payload).delete_prefix("# AGENTS.md instructions\n\n<INSTRUCTIONS>\n")
    root = text[/\nInstructions for (.+):\n\nRoot rule/, 1]
    assert(text == "Global rule.\n\nInstructions for #{root}:\n\nRoot rule.\n\n" \
                   "Instructions for #{root}/a/b:\n\nNested override.\n</INSTRUCTIONS>",
           "project AGENTS.md files were sent as #{text.inspect}")
  when "unfinished"
    assert(payload.fetch("input").length == request_number + 1, "the unfinished answer was not replayed")
  when "crash"
    if request_number == 2
      items = payload.fetch("input").map { |item| item["type"] == "message" ? item.dig("content", 0, "text") : item["type"] }
      assert(items == ["Create the requested file", "function_call", "function_call_output",
                       "<turn_aborted>\nMicroCodex stopped before the turn ended\n</turn_aborted>", "Go on"],
             "the killed turn was resumed as #{items.inspect}")
    end
  when "rate-limit", "http-error", "chunked-mixed-case", "long-header-line", "ipv6-host", "hostname-v4", "hostname-v6"
    validate_coding_tools!(payload)
  when "remote-503", "interrupt-retry"
    validate_coding_tools!(payload)
  when "remote-continue"
    validate_coding_tools!(payload)
    inputs = payload.fetch("input")
    assert(inputs.any? { |item| item.dig("content", 0, "text")&.include?("<turn_aborted>") },
           "resumed request did not include the aborted turn marker")
  when "stream-error", "stream-drop"
    validate_coding_tools!(payload)
  when "tool-drop"
    validate_coding_tools!(payload)
    if request_number == 2
      assert(payload.fetch("input").include?({"type" => "function_call_output", "call_id" => "call_write",
                                              "output" => "Created result.txt"}),
             "the interrupted turn lost an earlier tool result")
      validate_dropped_calls!(payload)
    end
  when "tool-drop-resume"
    validate_dropped_calls!(payload)
  when "paste"
    validate_coding_tools!(payload)
    expected = "before\n#{"x" * 1001}\nafter"
    assert(input_text(payload) == expected,
           "multiline paste was submitted early or changed before sending")
  when "image-prompt"
    assert(last_user_content(payload) ==
             ['<image name=[Image #1] path="one.gif">', [:gif, "GIF89a one"],
              '</image> <image name=[Image #2] path="two.webp">', [:webp, "RIFF1234WEBP two"], "</image> Compare these"],
           "the images were sent as #{last_user_content(payload)}")
  when "image-read" then validate_image_read!(request_number, payload)
  when "image-continue" then validate_image_read!(2, payload)
  when "image-paste"
    assert(last_user_content(payload) ==
             ['<image name=[Image #1] path="a dropped.gif">', [:gif, "GIF89a dropped"],
              '</image>, <image name=[Image #3] path="found.gif">', [:gif, "GIF89a found"],
              '</image> @"docs/with space.txt"  <image name=[Image #4] path="clipboard">',
              [:png, "\x89PNG\r\n\x1A\nclipboard".b], "</image>"],
           "the images were sent as #{last_user_content(payload)}")
  when "invisible-paste"
    validate_coding_tools!(payload)
    expected = "before\u200bafter"
    assert(input_text(payload) == expected,
           "invisible paste was changed before sending")
  when "invisible-paste-edited"
    validate_coding_tools!(payload)
    assert(input_text(payload) == "replacement",
           "edited paste label left a partial marker in the prompt")
  when "keybindings"
    validate_coding_tools!(payload)
    expected = ["alpha t1op\nmiddle2D\nbottom3", "draft", "alpha t1op?日\nmiddle2D\nbottom3!",
                "say: Hello from speech"].fetch(request_number)
    assert(last_user_text(payload) == expected,
           "composer keybindings sent #{last_user_text(payload).inspect}, not #{expected.inspect}")
  when "path-mentions"
    # The folders of the test are in a directory that changes with every run.
    sent = last_user_text(payload).gsub(%r{/\S*/mentions/}, "/mentions/")
    expected = ["what is \"@\"", "see @src/alpha.txt and @not-there", "@one/2/3/4/edge.txt @beyond",
                "@one/2/3/4/5/beyond.txt @one/2/",
                "@secret @package @.hidden/secret.txt @node_modules/package.txt",
                "@/mentions/outside/deep/far.txt @/mentions/user/home.txt @\"src/spaced name.txt\"",
                "@src/loop/ @src/alpha.txt", "@src/later @src/later.txt", "@alpha",
                "@src/loop/ @src/alpha.txt !"].fetch(request_number)
    assert(sent.strip == expected, "path mentions sent #{sent.inspect}, not #{expected.inspect}")
  when "slash-commands"
    validate_coding_tools!(payload) unless [3, 4].include?(request_number)
    input = payload.fetch("input")
    case request_number
    when 0
      assert(payload["model"] == "gpt-6.3-astra", "the first slash-command turn did not use the default model")
      assert(payload.dig("reasoning", "effort") == "high",
             "/effort picker did not change the reasoning effort to high")
      assert(input.length == 1 && input_text(payload) == "/etc/hosts is fine",
             "slash commands were sent to the model, or an unknown /word was not sent as a message")
    when 1
      assert(payload["model"] == "gpt-6.3-astra", "the second slash-command turn did not keep the default model")
      assert(payload.dig("reasoning", "effort") == "high",
             "second turn did not keep the selected reasoning effort")
      assert(input.length == 3 && input.last.dig("content", 0, "text") == "second",
             "/new reset the conversation while a turn was running")
    when 2
      assert(payload["model"] == "gpt-6.2-sol", "/model picker did not change the model to gpt-6.2-sol")
      assert(payload.dig("reasoning", "effort") == "low",
             "/effort low did not change the reasoning effort")
      assert(input.length == 1 && input_text(payload) == "third",
             "/new did not start a new conversation")
    when 3, 4 # The first manual compaction request is interrupted and retried by the user.
      validate_compaction!(payload)
      assert(compaction_shape(payload) == "third,Command test reply,trigger",
             "/compact did not compact exactly the completed conversation")
    when 5
      validate_same_prompt!(payload)
      assert(compaction_shape(payload) == "third,Third turn,after compact", "next turn did not use the compacted context")
    when 6
      assert(input.length == 1 && input_text(payload) == "third again",
             "/rewind did not drop the later turns and the compaction that covered them")
    when 7
      assert(tool_names(payload).include?("ask_user_question"),
             "an interactive session did not offer the ask_user_question tool")
      assert(input.length == 1 && input_text(payload) == "Ask me", "the question turn did not receive its prompt")
    when 8, 10
      output = input.last
      assert(output["type"] == "function_call_output" && output["output"].include?("End your turn now"),
             "ask_user_question did not tell the model to end its turn")
    when 9
      assert(last_user_text(payload) == QUESTION_ANSWERS,
             "the answers were not sent as the next user message")
    when 11
      assert(payload["model"] == "gpt-6.3-astra" && input_text(payload) == "Ask me" && last_user_text(payload) == "kept",
             "cancelling the /resume picker did not keep the conversation")
    when 12
      assert(payload["model"] == "gpt-6.2-sol", "/resume did not bring back the conversation's model")
      assert(input.values_at(0, 2, 4).map { |item| item.dig("content", 0, "text") } ==
               ["/etc/hosts is fine", "second", "fourth"], "/resume did not continue the chosen conversation")
    end
  when "workspace-snapshots"
    validate_coding_tools!(payload)
    texts = payload.fetch("input").select { |item| item["type"] == "message" }
                   .map { |item| item.dig("content", 0, "text") }
    expected = {
      0 => ["Change the notes"],
      2 => ["Change the notes"],
      3 => ["Change the notes", "Left alone", "Write second"],
      5 => ["Change the notes", "Left alone", "Write second"]
    }
    if expected.key?(request_number)
      assert(texts == expected[request_number],
             "workspace-snapshots request #{request_number} sent #{texts.inspect}, not #{expected[request_number].inspect}")
    end
  when "model-resume"
    validate_coding_tools!(payload)
    assert(payload["model"] == "gpt-6.2-sol", "resume did not use the model chosen with /model")
    input = payload.fetch("input")
    assert(input.any? { |item| item.dig("content", 0, "text") == "second" },
           "resumed request did not replay the turns before the model change")
    assert(input.last.dig("content", 0, "text") == "After the switch",
           "resumed request did not append the new user message")
  when "tool-write", "tool-write-retry"
    validate_coding_tools!(payload)
    assert(!tool_names(payload).include?("ask_user_question"),
           "a one-shot prompt offered ask_user_question with no user to answer")
    if request_number.zero?
      assert(input_text(payload) == "Create the requested file",
             "tool scenario did not receive the user prompt")
    else
      input = payload.fetch("input")
      assert(input.any? { |item| item["type"] == "function_call" &&
                                item["call_id"] == "call_write" && item["name"] == "write" },
             "second request did not replay the function call")
      assert(input.any? { |item| item == {"type" => "function_call_output",
                                         "call_id" => "call_write",
                                         "output" => "Created result.txt"} },
             "second request did not contain the real tool output")
    end
  when "tool-edit"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Edit the requested file",
             "edit scenario did not receive the user prompt")
    else
      input = payload.fetch("input")
      assert(input.any? { |item| item["type"] == "function_call" &&
                                item["call_id"] == "call_edit" && item["name"] == "edit" },
             "second request did not replay the edit call")
      assert(input.any? { |item| item == {"type" => "function_call_output",
                                         "call_id" => "call_edit",
                                         "output" => "Edited edit-target.txt"} },
             "second request did not contain the edit result")
    end
  when "tool-edit-batch"
    validate_coding_tools!(payload)
    unless request_number.zero?
      outputs = payload.fetch("input").select { |item| item["type"] == "function_call_output" }
      assert(outputs.map { |item| item["output"] } == ["Edited edit-batch.txt"] * EDIT_BATCH.size,
             "an edit of the batch failed")
    end
  when "tool-shell-env"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Read the shell environment",
             "shell environment scenario did not receive the prompt")
    else
      output = payload.fetch("input").find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_shell_env"
      end
      assert(output, "shell environment request did not contain a tool output")
      parsed = JSON.parse(output.fetch("output"))
      assert(parsed == {"stdout" => "loaded-from-bashrc", "stderr" => "", "exit_code" => 0},
             "shell tool did not restore the user's bashrc environment")
    end
  when "tool-bash-denied"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Try a denied shell command",
             "denied shell scenario did not receive the prompt")
    else
      output = payload.fetch("input").find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_bash_denied"
      end
      assert(output, "denied shell request did not contain a tool output")
      assert(output.fetch("output") ==
               "Error: command denied: forced file removal is blocked",
             "dangerous shell command was not rejected by the denylist")
    end
  when "tool-bash-denied-args"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Try a denied git reset",
             "denied shell scenario did not receive the prompt")
    else
      output = payload.fetch("input").find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_bash_denied_args"
      end
      assert(output, "denied shell request did not contain a tool output")
      assert(output.fetch("output") ==
               "Error: command denied: git reset --hard is blocked",
             "dangerous shell command was not rejected by the denylist")
    end
  when "tool-timeout"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Run a slow shell command",
             "timeout scenario did not receive the prompt")
    else
      output = payload.fetch("input").find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_slow"
      end
      assert(output, "timeout request did not contain a tool output")
      assert(output.fetch("output") ==
               "Error: Tool execution timed out after 2 seconds",
             "slow tool call did not time out with the expected error")
    end
  when "tool-timeout-batch"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Read the blocked pipes",
             "timeout batch scenario did not receive the prompt")
    else
      outputs = payload.fetch("input").select { |item| item["type"] == "function_call_output" }
      assert(outputs.map { |item| item["call_id"] } == BLOCKED_READ_CALLS,
             "timeout batch request did not contain every tool output in call order")
      assert(outputs.all? { |item| item["output"] == "Error: Tool execution timed out after 1 seconds" },
             "blocked reads did not time out with the expected error")
    end
  when "tool-finish-order"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Run a slow and a fast command",
             "finish order scenario did not receive the prompt")
    else
      outputs = payload.fetch("input").select { |item| item["type"] == "function_call_output" }
      assert(outputs.map { |item| item["call_id"] } == %w[call_slow_first call_fast_second],
             "finish order request did not contain the tool outputs in call order")
    end
  when "tool-read-binary"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Read the binary file",
             "binary read scenario did not receive the prompt")
    else
      output = payload.fetch("input").find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_read_binary"
      end
      assert(output, "binary read request did not contain a tool output")
      # JSON must be UTF-8, so each byte that is not valid UTF-8 arrives as U+FFFD.
      assert(output.fetch("output") == "bplist00\uFFFD\uFFFD \uFFFD\uFFFD \uFFFD\uFFFD\uFFFD caf\u00E9\n",
             "binary read output was not sent as valid UTF-8")
    end
  when "incomplete-output"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Start incomplete response test",
             "incomplete response scenario did not receive its first prompt")
    else
      input = payload.fetch("input")
      assert(input.any? { |item| item["role"] == "assistant" &&
                                item.dig("content", 0, "text") == "Partial limited answer" },
             "continued request lost the limit-interrupted assistant output")
      assert(input.any? { |item| item["role"] == "user" &&
                                item.dig("content", 0, "text")&.include?("max_output_tokens") },
             "continued request did not preserve the response limit error")
      assert(input.last.dig("content", 0, "text") == "continue",
             "continued request did not append the follow-up prompt")
    end
  when "steer"
    items = payload.fetch("input").map { |item| item.dig("content", 0, "text") || item["type"] }
    expected = ["Start steering test", "function_call", "function_call_output", "first\n\nsecond", "First answer", "third"]
    assert(items.last([1, 4, 6][request_number]) == expected.first([1, 4, 6][request_number]),
           "steering messages were misplaced: #{items}")
    if request_number == 1
      # Hold the final answer until serve has read the message sent meanwhile.
      log = File.join(File.dirname(ARGV[2]), "serve-steer.log")
      sleep 0.01 until File.read(log).scan("Expected").size == 2
    end
  when "background"
    validate_background!(request_number, payload)
  when "background-serve"
    assert(last_user_text(payload).include?("ended with exit code 0: until grep"), "serve did not report the command") if request_number == 2
  when "receipt"
    assert(!JSON.generate(payload).include?("new tokens"), "the model was sent the receipt")
  when "background-prompt"
    assert(payload.fetch("instructions").include?("background commands stop with it"),
           "a one-shot prompt did not say when its session ends")
    BACKGROUND_STARTED << true if last_user_text(payload).include?("ended with exit code 3: exit 3\n")
  when "hook-steer"
    texts = payload.fetch("input").filter_map { |item| item.dig("content", 0, "text") }
    assert(texts.none? { |text| text.include?("rejected") }, "a rejected steering message reached the model")
  when "interrupt-output"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Start interrupt test",
             "interruption scenario did not receive its first prompt")
    else
      input = payload.fetch("input")
      assert(input.any? { |item| item["role"] == "assistant" &&
                                item.dig("content", 0, "text") == "Partial answer" },
             "continued request lost partial assistant output")
      assert(input.any? { |item| item["role"] == "user" &&
                                item.dig("content", 0, "text")&.include?("<turn_aborted>") },
             "continued request did not contain the interrupted-turn marker")
      assert(input.last.dig("content", 0, "text") == "continue",
             "continued request did not append the follow-up prompt")
    end
  when "interrupt-tool"
    validate_coding_tools!(payload)
    if request_number.zero?
      assert(input_text(payload) == "Start interrupted tool test",
             "tool interruption scenario did not receive its first prompt")
    else
      input = payload.fetch("input")
      assert(input.any? { |item| item["type"] == "function_call" &&
                                item["call_id"] == "call_sleep" },
             "continued request lost the interrupted function call")
      output = input.find do |item|
        item["type"] == "function_call_output" && item["call_id"] == "call_sleep"
      end
      assert(output && output["output"].include?("interrupted"),
             "continued request did not pair the function call with an interruption output")
      assert(input.any? { |item| item["role"] == "user" &&
                                item.dig("content", 0, "text")&.include?("<turn_aborted>") },
             "tool interruption did not contain the interrupted-turn marker")
      assert(input.last.dig("content", 0, "text") == "continue",
             "tool interruption did not append the follow-up prompt")
    end
  when "conversation-first"
    validate_coding_tools!(payload)
    assert(input_text(payload) == "Remember alpha",
           "saved conversation did not receive its first prompt")
  when "conversation-resume"
    validate_coding_tools!(payload)
    assert(payload["model"] == "test-model", "resume did not restore the saved model")
    input = payload.fetch("input")
    assert(input.any? { |item| item.dig("content", 0, "text") == "Remember alpha" },
           "resumed request did not replay the saved user message")
    assert(input.any? { |item| item.dig("content", 0, "text") == "Alpha stored" },
           "resumed request did not replay the saved assistant message")
    assert(input.last.dig("content", 0, "text") == "Recall beta",
           "resumed request did not append the new user message")
  when "compaction-seed"
    validate_coding_tools!(payload)
    assert(input_text(payload) == "Seed compactable context",
           "compaction seed did not receive its prompt")
  when "context-error-seed"
    validate_coding_tools!(payload)
    assert(input_text(payload) == "Seed context error recovery",
           "context-error seed did not receive its prompt")
  when "compaction-resume"
    assert(payload["model"] == "test-model", "compaction resume did not restore the saved model")
    if request_number.zero?
      validate_compaction!(payload)
    elsif request_number == 1
      validate_summary!(payload)
      assert(payload.fetch("input").any? do |item|
               item.dig("content", 0, "text") == "Seed compactable context"
             end, "summary request did not contain the old conversation")
    else
      validate_coding_tools!(payload)
      validate_same_prompt!(payload)
      input = payload.fetch("input")
      summary = input.first.dig("content", 0, "text")
      assert(summary.include?("<conversation_summary>"),
             "post-compaction request did not begin with a summary")
      assert(summary.include?("The seed established compactable state."),
             "post-compaction request did not contain the generated summary")
      assert(input.none? { |item| item.dig("content", 0, "text") == "Seed response" },
             "post-compaction request retained summarized assistant history")
      assert(input.last.dig("content", 0, "text") == "Continue after compaction",
             "post-compaction request did not retain the active user message")
    end
  when "context-error-retry"
    validate_same_prompt!(payload)
    expected = ["Seed context error recovery,Context error seed response,Recover from context error",
                "Seed context error recovery,Context error seed response,trigger",
                "Seed context error recovery,Recovered context,Recover from context error"].fetch(request_number)
    assert(compaction_shape(payload) == expected, "context-error retry sent #{compaction_shape(payload)}")
  when *COMPACTION_STEPS.keys
    validate_same_prompt!(payload)
    shape = compaction_shape(payload)
    assert(COMPACTION_STEPS.fetch(scenario).key?(shape), "unexpected input: #{shape}")
  else
    raise "unknown mock scenario #{scenario.inspect}"
  end
end

def sse(*events)
  events.map { |event| "data: #{JSON.generate(event)}\n\n" }.join
end

def completed(input_tokens: 10)
  {type: "response.completed", response: {usage: {input_tokens: input_tokens}}}
end

def message_response(text, input_tokens: 10)
  sse(
    {type: "response.output_text.delta", delta: text},
    {type: "response.output_item.done",
     item: {type: "message", role: "assistant",
            content: [{type: "output_text", text: text}]}},
    completed(input_tokens: input_tokens)
  )
end

def incomplete_response(text)
  sse(
    {type: "response.output_text.delta", delta: text},
    {type: "response.incomplete",
     response: {incomplete_details: {reason: "max_output_tokens"}}}
  )
end

def text_response
  message_response("Hello, world!")
end

def tool_call_response
  arguments = JSON.generate(path: "result.txt", content: "made by tool\n")
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_write", name: "write",
            arguments: arguments}},
    completed
  )
end

# The workspace-snapshots scenario changes notes.txt with the edit tool.
def notes_call_response(new_content)
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_notes", name: "edit",
            arguments: JSON.generate(path: "notes.txt", old_content: "original", new_content: new_content)}},
    completed
  )
end

def tool_final_response
  sse(
    {type: "response.output_item.done",
     item: {type: "message", role: "assistant",
            content: [{type: "output_text", text: "Created result.txt"}]}},
    completed
  )
end

def edit_call_response
  arguments = JSON.generate(path: "edit-target.txt", old_content: "line two",
                            new_content: "line two changed")
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_edit", name: "edit",
            arguments: arguments}},
    completed
  )
end

# Each call changes its own line of the same file.
EDIT_BATCH = (1..16).freeze

def edit_batch_response
  calls = EDIT_BATCH.map do |number|
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_edit_#{number}", name: "edit",
            arguments: JSON.generate(path: "edit-batch.txt", old_content: "line #{number}.",
                                     new_content: "changed #{number}.")}}
  end
  sse(*calls, completed)
end

def shell_env_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_shell_env", name: "bash",
            arguments: JSON.generate(command: "printf '%s' \"$MICROCODEX_RC_VALUE\"")}},
    completed
  )
end

def denied_bash_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_bash_denied", name: "bash",
            arguments: JSON.generate(command: "rm -rf denylist-sentinel")}},
    completed
  )
end

# An argument with an "n" before the flag once slipped past the regex deny-list.
def denied_bash_args_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_bash_denied_args", name: "bash",
            arguments: JSON.generate(command: "git reset main --hard")}},
    completed
  )
end

def sleep_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_sleep", name: "bash",
            arguments: JSON.generate(command: "sleep 30")}},
    completed
  )
end

def timeout_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_slow", name: "bash",
            arguments: JSON.generate(command: "sleep 30")}},
    completed
  )
end

# The slow call is made first, so its ToolFinished comes second only when
# results are reported as calls finish.
def finish_order_calls_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_slow_first", name: "bash",
            arguments: JSON.generate(command: "sleep 3; printf slow")}},
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_fast_second", name: "bash",
            arguments: JSON.generate(command: "printf fast")}},
    completed
  )
end

# A read of a FIFO with no writer blocks in open() and never observes its stop
# token, so these calls exercise the non-cooperative timeout path.
BLOCKED_READ_CALLS = %w[call_fifo_1 call_fifo_2 call_fifo_3 call_fifo_4].freeze

def blocked_read_calls_response
  calls = BLOCKED_READ_CALLS.each_with_index.map do |call_id, index|
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: call_id, name: "read",
            arguments: JSON.generate(path: "fifo-#{index + 1}", offset: 0, limit: 16)}}
  end
  sse(*calls, completed)
end

def binary_read_call_response
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_read_binary", name: "read",
            arguments: JSON.generate(path: "binary.plist", offset: 0, limit: 64)}},
    completed
  )
end

# The stream drops after these calls and before response.completed, so neither
# may run.
DROPPED_CALLS = %w[call_dropped_1 call_dropped_2].map do |call_id|
  {type: "function_call", call_id: call_id, name: "bash", arguments: JSON.generate(command: "touch #{call_id}")}
end.freeze

def dropped_calls_events
  sse(*DROPPED_CALLS.map { |call| {type: "response.output_item.done", item: call} })
end

# The API rejects a request with a call that has no output.
def validate_dropped_calls!(payload)
  input = payload.fetch("input")
  calls, outputs = %w[function_call function_call_output].map do |type|
    input.select { |item| item["type"] == type }.map { |item| item["call_id"] }
  end
  assert(calls == outputs && calls.uniq == calls, "calls #{calls.inspect} were answered by #{outputs.inspect}")
  first = input.index { |item| item["call_id"] == DROPPED_CALLS.first[:call_id] }
  assert(first, "the request lost the calls of the dropped stream")
  answers = DROPPED_CALLS.map do |call|
    {type: "function_call_output", call_id: call[:call_id],
     output: "Error: The turn was interrupted before this tool call ran"}
  end
  assert(input[first, 4] == JSON.parse(JSON.generate(DROPPED_CALLS + answers)),
         "the dropped calls were replayed as #{input[first, 4].inspect}")
  assert(input[first + 4].dig("content", 0, "text").start_with?("<turn_aborted>\nHTTP request failed: "),
         "the marker does not follow the outputs of the dropped calls")
  assert(last_user_text(payload) == "continue", "the request did not end with the new message")
end

def service_unavailable
  [503, "Service Unavailable", "application/json", JSON.generate(error: {message: "service unavailable"})]
end

def response_for(scenario, request_number)
  case scenario
  when "hook-free-prompt" then [200, "OK", "text/event-stream", message_response("Received")]
  when "hook-free-read"
    call = {type: "function_call", call_id: "large_read", name: "read",
            arguments: JSON.generate(path: "large", offset: 0, limit: 128 * 1024 * 1024)}
    body = request_number.zero? ? sse({type: "response.output_item.done", item: call}, completed) : message_response("Recovered")
    [200, "OK", "text/event-stream", body]
  when "hook-spill" then [200, "OK", "text/event-stream", message_response("Recovered")]
  when "hook-safety"
    [200, "OK", "text/event-stream", request_number.zero? ? shell_env_call_response : message_response("Guarded")]
  when "hooks", "hook-deny", "hook-steer", "hook-timeout"
    body = request_number.zero? ? tool_call_response : message_response(request_number == 1 ? "First" : "Second")
    [200, "OK", "text/event-stream", body]
  when "context-window"
    body = case request_number
           when 0 then sub_agent_call_response(task: "Print the context window")
           when 1
             sse({type: "response.output_item.done",
                  item: {type: "function_call", call_id: "call_window", name: "bash",
                         arguments: JSON.generate(command: "printf %s \"$MICROCODEX_CONTEXT_WINDOW_TOKENS\"")}},
                 completed)
           else message_response("The window is set", input_tokens: 120_000)
           end
    [200, "OK", "text/event-stream", body]
  when "sub-agent" then [200, "OK", "text/event-stream", sub_agent_response(request_number)]
  when "sub-agent-interrupt"
    body = request_number.zero? ? sub_agent_call_response(task: "Run a long command") : long_command_call_response
    [200, "OK", "text/event-stream", body]
  when "text" then [200, "OK", "text/event-stream", text_response]
  when "image-prompt", "image-paste" then [200, "OK", "text/event-stream", message_response("Images received")]
  when "image-continue" then [200, "OK", "text/event-stream", message_response("Still not readable")]
  when "image-read"
    return [400, "Bad Request", "application/json", JSON.generate(error: {message: IMAGE_REFUSAL})] if request_number == 1

    body = request_number.zero? ? image_reads_response : message_response("Not readable")
    [200, "OK", "text/event-stream", body]
  when "ipv6-host" then [200, "OK", "text/event-stream", message_response("Hello over IPv6")]
  when "hostname-v4", "hostname-v6" then [200, "OK", "text/event-stream", message_response("Hello by name")]
  when "effort" then [200, "OK", "text/event-stream", text_response]
  when "effort-env" then [200, "OK", "text/event-stream", text_response]
  when "fast", "standard-speed" then [200, "OK", "text/event-stream", text_response]
  when "fast-serve"
    body = case request_number
           when 0, 3 then sub_agent_call_response(task: "Say hello")
           when 1, 4 then message_response("Hello")
           else message_response("Done", input_tokens: request_number == 2 ? 120_000 : 130_000)
           end
    [200, "OK", "text/event-stream", body]
  when "effort-persistent" then [200, "OK", "text/event-stream", text_response]
  when "effort-ultra" then [200, "OK", "text/event-stream", text_response]
  when "agents-md", "agents-md-override"
    [200, "OK", "text/event-stream", message_response("Instructions received")]
  when "paste" then [200, "OK", "text/event-stream", message_response("Paste received")]
  when "invisible-paste"
    [200, "OK", "text/event-stream", message_response("Invisible paste received")]
  when "invisible-paste-edited"
    [200, "OK", "text/event-stream", message_response("Edited paste received")]
  when "keybindings" # The last reply fills a large window.
    [200, "OK", "text/event-stream", message_response("Keys received " * (request_number == 3 ? 10_000 : 1))]
  when "path-mentions"
    [200, "OK", "text/event-stream", message_response("Keys received")]
  when "slash-commands"
    case request_number
    when 7 then [200, "OK", "text/event-stream", question_call_response("call_ask", QUESTIONS)]
    when 9 then [200, "OK", "text/event-stream", question_call_response("call_ask_again", DISMISSED_QUESTIONS)]
    when 4 then [200, "OK", "text/event-stream", compaction_response("Third turn")]
    else [200, "OK", "text/event-stream", message_response("Command test reply", input_tokens: 120_000)]
    end
  when "workspace-snapshots"
    case request_number
    when 0 then [200, "OK", "text/event-stream", notes_call_response("changed")]
    when 1 then [200, "OK", "text/event-stream", message_response("Notes changed")]
    when 2 then [200, "OK", "text/event-stream", message_response("Left alone")]
    when 3 then [200, "OK", "text/event-stream", notes_call_response("second")]
    when 4 then [200, "OK", "text/event-stream", message_response("Second written")]
    else [200, "OK", "text/event-stream", message_response("Forked reply")]
    end
  when "model-resume" then [200, "OK", "text/event-stream", message_response("Resumed with the new model")]
  when "http-error" # A used-up plan, which a retry cannot help.
    [429, "Too Many Requests", "application/json",
     JSON.generate(error: {type: "usage_limit_reached", message: "rate limited"})]
  when "rate-limit"
    case request_number
    when 0
      [429, "Too Many Requests", "application/json", JSON.generate(error: {message: "slow down"}), "Retry-After: 2\r\n"]
    when 1
      [200, "OK", "text/event-stream",
       sse({type: "response.failed", response: {error: {code: "rate_limit_exceeded", message: "tokens per minute"}}})]
    else [200, "OK", "text/event-stream", message_response("Allowed again")]
    end
  when "agents-md-project" then [200, "OK", "text/event-stream", message_response("Instructions received")]
  when "unfinished"
    final = completed
    final[:response][:end_turn] = !request_number.zero?
    text = request_number.zero? ? "Still working. " : "Done."
    [200, "OK", "text/event-stream",
     sse({type: "response.output_text.delta", delta: text},
         {type: "response.output_item.done",
          item: {type: "message", role: "assistant", content: [{type: "output_text", text: text}]}}, final)]
  when "crash"
    # The test kills the client when it sees the file, during its second request.
    [200, "OK", "text/event-stream", request_number.zero? ? tool_call_response : message_response("Resumed")]
  when "remote-503", "interrupt-retry" then service_unavailable
  when "remote-continue"
    [200, "OK", "text/event-stream", message_response("Continued after remote failure")]
  when "tool-drop"
    [200, "OK", "text/event-stream",
     request_number.zero? ? tool_call_response : message_response("Continued after the drop")]
  when "tool-drop-resume"
    [200, "OK", "text/event-stream", message_response("Continued after the drop")]
  when "stream-error"
    [200, "OK", "text/event-stream",
     sse(
       {type: "response.output_text.delta", delta: "doomed\n"},
       {type: "response.failed", response: {error: {message: "boom"}}}
     )]
  when "tool-write", "tool-write-retry"
    if scenario == "tool-write-retry"
      return nil if request_number == 1 # Close the socket before sending any headers.
      return service_unavailable if request_number == 2
    end
    [200, "OK", "text/event-stream",
     request_number.zero? ? tool_call_response : tool_final_response]
  when "tool-edit"
    [200, "OK", "text/event-stream",
     request_number.zero? ? edit_call_response : message_response("Edited edit-target.txt")]
  when "tool-edit-batch"
    [200, "OK", "text/event-stream",
     request_number.zero? ? edit_batch_response : message_response("Edited every line")]
  when "tool-shell-env"
    [200, "OK", "text/event-stream",
     request_number.zero? ? shell_env_call_response : message_response("Shell environment loaded")]
  when "tool-bash-denied"
    [200, "OK", "text/event-stream",
     request_number.zero? ? denied_bash_call_response : message_response("Dangerous command blocked")]
  when "tool-bash-denied-args"
    [200, "OK", "text/event-stream",
     request_number.zero? ? denied_bash_args_call_response : message_response("Dangerous command blocked")]
  when "tool-timeout"
    [200, "OK", "text/event-stream",
     request_number.zero? ? timeout_call_response : message_response("Slow command timed out")]
  when "tool-timeout-batch"
    [200, "OK", "text/event-stream",
     request_number.zero? ? blocked_read_calls_response : message_response("Blocked reads timed out")]
  when "tool-finish-order"
    [200, "OK", "text/event-stream",
     request_number.zero? ? finish_order_calls_response : message_response("Both commands finished")]
  when "tool-read-binary"
    [200, "OK", "text/event-stream",
     request_number.zero? ? binary_read_call_response : message_response("Read the binary file")]
  when "incomplete-output"
    body = request_number.zero? ? incomplete_response("Partial limited answer") :
                                  message_response("Continued limited answer")
    [200, "OK", "text/event-stream", body]
  when "steer"
    call = {type: "function_call", call_id: "call_wait", name: "bash",
            arguments: JSON.generate(command: %(until grep -q Expec[t]ed "$STEER_LOG"; do sleep 0.01; done))}
    [200, "OK", "text/event-stream",
     [sse({type: "response.output_item.done", item: call}, completed),
      message_response("First answer"), message_response("Third answer")][request_number]]
  when "background"
    calls = BACKGROUND_COMMANDS.map { |command| {command: command, background: true} } + [{command: "printf foreground"}]
    [200, "OK", "text/event-stream",
     [bash_calls_response(*calls), message_response("All started"), message_response("It went"),
      message_response("Noted")][request_number]]
  when "background-serve"
    command = %(until grep -q turn_comp[l]eted "$SERVE_LOG"; do sleep 0.01; done)
    [200, "OK", "text/event-stream",
     [bash_calls_response({command: command, background: true}), message_response("Waiting"),
      message_response("It ended")][request_number]]
  when "receipt"
    # The commands of the first turn change files where no tool reports it.
    calls = [{command: "echo new > made.txt; echo four >> edit-target.txt"}, {command: "exit 3"},
             {command: "exit 4"}, {command: "sleep 61", background: true}]
    usage = {input_tokens: 9000, input_tokens_details: {cached_tokens: 8000}, output_tokens: 1500}
    [200, "OK", "text/event-stream",
     [bash_calls_response(*calls),
      sse({type: "response.output_text.delta", delta: "All good"}, {type: "response.completed", response: {usage: usage}}),
      bash_calls_response({command: "true"}), message_response("Nothing to do")][request_number]]
  when "background-prompt"
    # The model works on until the message about the first command arrives.
    commands = [{command: "exit 3", background: true}, {command: "echo $$ > left.pid; sleep 61", background: true}]
    commands = [{command: "sleep 0.05"}] unless request_number.zero?
    [200, "OK", "text/event-stream",
     BACKGROUND_STARTED.empty? ? bash_calls_response(*commands) : message_response("It failed")]
  when "interrupt-output"
    [200, "OK", "text/event-stream", message_response("Continued partial answer")]
  when "interrupt-tool"
    [200, "OK", "text/event-stream",
     request_number.zero? ? sleep_call_response : message_response("Continued after tool interruption")]
  when "conversation-first"
    [200, "OK", "text/event-stream", message_response("Alpha stored")]
  when "conversation-resume"
    [200, "OK", "text/event-stream", message_response("Alpha and beta recalled")]
  when "compaction-seed"
    [200, "OK", "text/event-stream", message_response("Seed response")]
  when "context-error-seed"
    [200, "OK", "text/event-stream", message_response("Context error seed response")]
  when "compaction-resume"
    # An endpoint that cannot compact.
    return [400, "Bad Request", "application/json", JSON.generate(detail: "Unknown item")] if request_number.zero?

    text = request_number == 1 ? "The seed established compactable state." : "Continued from compacted state"
    [200, "OK", "text/event-stream", message_response(text)]
  when "default-model"
    [200, "OK", "text/event-stream", message_response("Hello from the default model!")]
  when "context-error-retry"
    case request_number
    when 0
      [400, "Bad Request", "application/json",
       JSON.generate(error: {message: "Your input exceeds the context window of this model"})]
    when 1
      [200, "OK", "text/event-stream", compaction_response("Recovered context")]
    else
      [200, "OK", "text/event-stream", message_response("Recovered after retry")]
    end
  end
end

def models_response(scenario)
  test_model_context_window = scenario == "compaction-resume" ? 2 : 272_000
  JSON.generate(models: [
    {
      slug: "gpt-6.3-astra",
      context_window: 272_000,
      max_context_window: 872_000,
      effective_context_window_percent: nil,
      auto_compact_token_limit: nil,
      service_tiers: [{id: "priority", name: "Fast", description: "2x speed, increased usage"}],
      default_service_tier: nil
    },
    {
      slug: "gpt-6.2-sol",
      context_window: 500_000,
      max_context_window: 872_000,
      effective_context_window_percent: nil,
      auto_compact_token_limit: nil
    },
    {
      slug: "gpt-6.2-astra",
      context_window: 272_000,
      max_context_window: 872_000,
      effective_context_window_percent: nil,
      auto_compact_token_limit: nil,
      service_tiers: [{id: "priority", name: "Fast", description: "2x speed, increased usage"}],
      default_service_tier: nil
    },
    {
      slug: "gpt-6-sol",
      context_window: 400_000,
      max_context_window: 400_000,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil,
      service_tiers: [{id: "priority", name: "Fast", description: "2x speed, increased usage"}],
      default_service_tier: "priority"
    },
    {
      slug: "gpt-6-astra",
      context_window: 400_000,
      max_context_window: 400_000,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil
    },
    {
      slug: "gpt-6-luna",
      context_window: 400_000,
      max_context_window: 400_000,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil
    },
    {
      slug: "gpt-5.6-sol",
      context_window: 272_000,
      max_context_window: 272_000,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil
    },
    {
      slug: "test-model",
      context_window: test_model_context_window,
      max_context_window: test_model_context_window,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil
    }
  ])
end

# The same reply in chunked encoding, with the coding name and chunk sizes in
# capitals: both are case-insensitive (RFC 9112 sections 7 and 7.1).
def send_chunked_response(socket, status, reason, content_type, body)
  chunks = body.b.scan(/.{1,40}/m).map { |chunk| "#{chunk.bytesize.to_s(16).upcase}\r\n#{chunk}\r\n" }
  socket.write(
    "HTTP/1.1 #{status} #{reason}\r\n" \
    "Content-Type: #{content_type}\r\n" \
    "Connection: close\r\n" \
    "Transfer-Encoding: Chunked\r\n\r\n#{chunks.join}0\r\n\r\n"
  )
end

def send_response(socket, status, reason, content_type, body, headers = "")
  socket.write(
    "HTTP/1.1 #{status} #{reason}\r\n" \
    "Content-Type: #{content_type}\r\n#{headers}" \
    "Connection: close\r\n" \
    "Content-Length: #{body.bytesize}\r\n\r\n#{body}"
  )
end

# tests/fuzz.rb loads this file for the helpers above and plays its own replies.
# The macOS app's tests load it too, but to run it.
return if defined?(Fuzz)

abort "usage: mock-server.rb SCENARIO PORT_FILE REQUEST_DIR" unless ARGV.length == 3

scenario, port_file, request_directory = ARGV
expected_requests = if COMPACTION_STEPS.key?(scenario)
                      COMPACTION_STEPS.fetch(scenario).length
                    elsif %w[context-error-retry compaction-resume hooks steer background-serve rate-limit crash image-read tool-drop].include?(scenario)
                      3
                    elsif %w[remote-503 tool-write-retry keybindings].include?(scenario)
                      4
                    elsif %w[interrupt-retry hook-deny hook-steer hook-timeout hook-safety hook-free-read].include?(scenario)
                      2
                    elsif scenario == "slash-commands"
                      13
                    elsif scenario == "path-mentions"
                      10
                    elsif %w[background receipt context-window].include?(scenario)
                      4
                    elsif scenario == "background-prompt"
                      100
                    elsif %w[workspace-snapshots fast-serve].include?(scenario)
                      6
                    elsif scenario == "sub-agent"
                      5
                    elsif scenario == "sub-agent-interrupt"
                      2
                    elsif %w[tool-write tool-edit tool-edit-batch tool-shell-env tool-bash-denied tool-bash-denied-args tool-timeout tool-timeout-batch tool-finish-order tool-read-binary incomplete-output interrupt-output interrupt-tool unfinished].include?(scenario)
                      2
                    else
                      1
                    end
# The hostname scenarios bind just one family behind a dual-stack name. The
# client must reach that listener and keep the original name in the Host header.
host = %w[ipv6-host hostname-v6].include?(scenario) ? "::1" : "127.0.0.1"
server = TCPServer.new(host, 0)
url_host = host.include?(":") ? "[#{host}]" : host
url_host = "localhost." if scenario.start_with?("hostname-")
File.write(port_file, "#{server.addr[1]}\n#{url_host}\n")
expected_host_header = "#{url_host}:#{server.addr[1]}"

# The login scenarios play the login server too. "login-renewal" refuses the
# saved token at startup and its replacement during the turn. "login-shared"
# serves two processes, which must get one new token between them.
def serve_login(server, scenario)
  valid = scenario == "login-renewal" ? %w[second third] : %w[second]
  refresh_tokens = %w[test-refresh-token second-refresh]
  token = nil
  answers_left = {"login-shared" => 2, "login-ended" => 0}.fetch(scenario, 1)
  renewals = 0
  loop do
    socket = server.accept
    request_line, headers, _body, payload = read_request(socket)
    if request_line == "POST /oauth/token HTTP/1.1"
      if scenario == "login-ended"
        send_response(socket, 400, "Bad Request", "application/json",
                      JSON.generate(error: "invalid_grant", error_description: "Log in again"))
        renewals += 1
        socket.close
        break if renewals == 2 # One for the models request, one for the turn.

        next
      end
      assert(payload == {"client_id" => "app_EMoamEEZ73f0CkXaXp7hrann", "grant_type" => "refresh_token",
                         "refresh_token" => refresh_tokens.shift}, "wrong renewal request: #{payload}")
      token = valid.shift
      assert(token, "the login was renewed too often")
      send_response(socket, 200, "OK", "application/json",
                    JSON.generate(access_token: token, id_token: nil, refresh_token: refresh_tokens.first))
    elsif token.nil? || headers["authorization"] != "Bearer #{token}" ||
          (scenario == "login-renewal" && token == "second" && request_line.start_with?("POST"))
      send_response(socket, 401, "Unauthorized", "application/json", JSON.generate(error: {message: "token expired"}))
    elsif request_line.start_with?("GET")
      send_response(socket, 200, "OK", "application/json", models_response(scenario))
    else
      send_response(socket, 200, "OK", "text/event-stream", message_response("Renewed"))
      answers_left -= 1
    end
    socket.close
    break if answers_left.zero? && scenario != "login-ended"
  end
  assert(valid.empty? || scenario == "login-ended", "the login was not renewed")
end

if scenario.start_with?("login-")
  begin
    Timeout.timeout(REQUEST_TIMEOUT) { serve_login(server, scenario) }
  rescue StandardError => error
    abort "mock server: #{error.message}"
  end
  exit
end

request_number = 0
last_attempt_at = nil
models_requested = false
while request_number < expected_requests
  socket = nil
  begin
    Timeout.timeout(REQUEST_TIMEOUT) do
      socket = server.accept
      request_line, headers, body, payload = read_request(socket)
      assert(headers["host"] == expected_host_header,
             "request sent Host #{headers["host"].inspect}, not #{expected_host_header.inspect}")
      FileUtils.mkdir_p(request_directory)
      if request_line.start_with?("GET ")
        # Every MicroCodex process queries it once, and a sub-agent is another process.
        assert(!models_requested || scenario.start_with?("sub-agent", "crash", "context-window", "fast-serve"), "models endpoint was queried more than once")
        validate_models_request!(request_line, headers)
        models_requested = true
        File.binwrite(File.join(request_directory, "models-request.txt"),
                      "#{request_line}\r\n#{headers.inspect}\r\n\r\n")
        if scenario == "chunked-mixed-case"
          send_chunked_response(socket, 200, "OK", "application/json", models_response(scenario))
        else
          send_response(socket, 200, "OK", "application/json", models_response(scenario))
        end
        expected_requests = 0 if scenario == "hooks-models-only"
        next
      end

      if scenario == "keybindings" && request_line != "POST /responses HTTP/1.1"
        send_response(socket, *dictation_response(request_line, headers, body))
        next
      end

      record = "#{request_line}\r\n#{headers.inspect}\r\n\r\n#{body}"
      File.binwrite(File.join(request_directory, "request-#{request_number + 1}.txt"), record)
      if scenario == "tool-write-retry" && request_number >= 2
        assert(record.b == File.binread(File.join(request_directory, "request-2.txt")),
               "retry changed the post-tool request")
      elsif scenario == "rate-limit"
        now = Process.clock_gettime(Process::CLOCK_MONOTONIC)
        assert(request_number.zero? || now - last_attempt_at >= 1.95, "retry arrived too soon")
        last_attempt_at = now
      elsif scenario == "remote-503"
        now = Process.clock_gettime(Process::CLOCK_MONOTONIC)
        if last_attempt_at
          # Lower bounds only, so slow CI workers are not penalized.
          assert(now - last_attempt_at >= (2**(request_number - 1)) - 0.05, "retry arrived too soon")
        end
        last_attempt_at = now
      end
      validate_common!(request_line, headers, payload)
      validate_scenario!(scenario, request_number, payload)
      assert(headers["x-codex-turn-state"] == (request_number.zero? ? nil : "sticky"),
             "a request of the turn lost its routing") if scenario == "compaction-turn"
      if (scenario == "interrupt-output" && request_number.zero?) || (scenario == "slash-commands" && request_number == 3)
        socket.write(
          "HTTP/1.1 200 OK\r\n" \
          "Content-Type: text/event-stream\r\n" \
          "Connection: close\r\n\r\n" \
          "#{sse(type: "response.output_text.delta", delta: "Partial answer")}"
        )
        sleep 0.1
        File.write(File.join(request_directory, "interrupt-ready"), "ready\n")
        begin
          loop do
            sleep 0.05
            socket.write(": waiting\n\n")
          end
        rescue Errno::EPIPE, Errno::ECONNRESET
          File.write(File.join(request_directory, "interrupt-observed"), "observed\n")
        end
      elsif scenario == "chunked-mixed-case"
        send_chunked_response(socket, 200, "OK", "text/event-stream", message_response("Hello in chunks"))
      elsif scenario == "long-header-line"
        # One header line over the client's 64 KiB limit. The client gives up
        # reading it and closes the connection.
        begin
          socket.write(
            "HTTP/1.1 200 OK\r\n" \
            "Content-Type: text/event-stream\r\n" \
            "X-Padding: #{"a" * 70_000}\r\n\r\n" \
            "#{message_response("Never read")}"
          )
        rescue Errno::EPIPE, Errno::ECONNRESET
          nil
        end
      elsif (scenario == "stream-drop" && request_number.zero?) || (scenario == "tool-drop" && request_number == 1)
        # Declare more bytes than sent, then drop the connection: the client
        # must treat this as a transport failure and abort the turn without
        # retrying.
        partial = if scenario == "tool-drop"
                    dropped_calls_events
                  else
                    sse(type: "response.output_text.delta", delta: "Partial then drop\n")
                  end
        socket.write(
          "HTTP/1.1 200 OK\r\n" \
          "Content-Type: text/event-stream\r\n" \
          "Content-Length: #{partial.bytesize + 512}\r\n\r\n" \
          "#{partial}"
        )
        socket.close
      else
        # Keep the first slash-command turn running long enough for the UI
        # test to try a command that is unavailable during a turn.
        sleep 1 if scenario == "slash-commands" && request_number.zero?
        if scenario == "crash" && request_number == 1
          File.write(File.join(request_directory, "crash-ready"), "ready\n")
          socket.read(1) # Returns once the killed client's connection closes.
        else
          reply = if COMPACTION_STEPS.key?(scenario)
                    compaction_step_response(scenario, payload)
                  else
                    response_for(scenario, request_number)
                  end
          send_response(socket, *reply) if reply
        end
        expected_requests = 0 if scenario == "background-prompt" && !BACKGROUND_STARTED.empty?
        expected_requests = 0 if scenario == "compaction-serve" && last_user_text(payload) == "Fourth"
        if scenario == "interrupt-retry" && request_number == 1
          File.write(File.join(request_directory, "interrupt-ready"), "ready\n")
        elsif scenario == "interrupt-tool" && request_number.zero?
          sleep 0.1
          File.write(File.join(request_directory, "interrupt-ready"), "ready\n")
        elsif scenario == "incomplete-output" && request_number.zero?
          File.write(File.join(request_directory, "incomplete-ready"), "ready\n")
        elsif %w[incomplete-output interrupt-output interrupt-tool].include?(scenario) && request_number == 1
          File.write(File.join(request_directory, "continued"), "continued\n")
        end
      end
      request_number += 1
    end
  rescue StandardError => error
    warn "mock server: #{error.message}"
    send_response(socket, 500, "Invalid Request", "application/json",
                  JSON.generate(error: {message: "mock request validation failed"})) if socket
    exit 1
  ensure
    socket&.close
  end
end
assert(models_requested, "models endpoint was not queried")
