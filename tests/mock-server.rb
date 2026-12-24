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
TOOL_ROUND_LIMIT = 128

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

  payload = body.empty? ? nil : JSON.parse(body)
  [request_line, header_map, body, payload]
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

# A summary request must repeat the start of a normal one, so that the server
# can reuse the prompt it cached. Only its last message and tool_choice differ.
PROMPT_START = {}

def prompt_start(payload)
  payload.slice("model", "instructions", "tools", "parallel_tool_calls", "reasoning", "prompt_cache_key")
end

def validate_summary!(payload)
  validate_coding_tools!(payload)
  assert(last_user_text(payload).start_with?("Summarize the conversation so far"), "no summary was requested")
  assert(payload["tool_choice"] == "none", "the summary request allowed tool calls")
  PROMPT_START[:summary] = prompt_start(payload)
end

def validate_same_prompt!(payload)
  assert(payload["tool_choice"] == "auto", "a normal request did not allow tool calls")
  assert(prompt_start(payload) == PROMPT_START.fetch(:summary), "the summary request changed the cached prompt")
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
    assert(instructions.include?("You are MicroCodex, a coding agent."),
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
    guidance = payload.fetch("instructions")
    assert(guidance.include?("AGENTS.override.md") && guidance.include?("$CODEX_HOME") &&
           !guidance.include?("CLAUDE.md"), "wrong OpenAI repository guidance")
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
  when "paste"
    validate_coding_tools!(payload)
    expected = "before\n#{"x" * 1001}\nafter"
    assert(input_text(payload) == expected,
           "multiline paste was submitted early or changed before sending")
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
    expected = ["alpha t1op\nmiddle2D\nbottom3", "draft", "alpha t1op?\nmiddle2D\nbottom3!"].fetch(request_number)
    assert(last_user_text(payload) == expected,
           "composer keybindings sent #{last_user_text(payload).inspect}, not #{expected.inspect}")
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
    when 3, 4 # The first manual summary request is interrupted and retried by the user.
      validate_summary!(payload)
      assert(input[0...-1].map { |item| item.dig("content", 0, "text") } == ["third", "Command test reply"],
             "/compact did not summarize exactly the completed conversation")
    when 5
      validate_same_prompt!(payload)
      assert(input.length == 2 && input_text(payload) == "<conversation_summary>\nThird turn summary\n</conversation_summary>" &&
               last_user_text(payload) == "after compact", "next turn did not use the manual summary")
    when 6
      assert(input.length == 1 && input_text(payload) == "third again",
             "/rewind did not drop the later turns and the summary that covered them")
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
  when "tool-round-limit"
    validate_coding_tools!(payload)
    input = payload.fetch("input")
    if request_number.zero?
      assert(input_text(payload) == "Start tool round limit test",
             "tool round limit scenario did not receive its first prompt")
    elsif request_number <= TOOL_ROUND_LIMIT
      previous_call_id = "call_round_#{request_number - 1}"
      assert(input.any? { |item| item["type"] == "function_call" &&
                                item["call_id"] == previous_call_id },
             "tool round request lost the previous function call")
      assert(input.any? { |item| item["type"] == "function_call_output" &&
                                item["call_id"] == previous_call_id },
             "tool round request lost the previous function output")
    else
      over_limit_call_id = "call_round_#{TOOL_ROUND_LIMIT}"
      assert(input.any? { |item| item["type"] == "function_call" &&
                                item["call_id"] == over_limit_call_id },
             "continued request lost the over-limit function call")
      skipped = input.find do |item|
        item["type"] == "function_call_output" && item["call_id"] == over_limit_call_id
      end
      assert(skipped && skipped.fetch("output").include?("was not executed"),
             "over-limit function call was not paired with a non-execution output")
      assert(input.any? { |item| item["role"] == "user" &&
                                item.dig("content", 0, "text")&.include?("maximum number of tool rounds") },
             "continued request did not explain the tool round limit")
      assert(input.last.dig("content", 0, "text") == "continue",
             "tool round continuation did not append the follow-up prompt")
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
    if request_number == 1
      validate_summary!(payload)
    else
      validate_coding_tools!(payload)
      input = payload.fetch("input")
      assert(input.last.dig("content", 0, "text") == "Recover from context error",
             "context-error retry lost the active user message")
      if request_number == 2
        validate_same_prompt!(payload)
        assert(input.first.dig("content", 0, "text").include?("<conversation_summary>"),
               "context-error retry did not install the summary")
      end
    end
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
  # Split a delta over two data fields, mixed CRLF and LF, then end the
  # stream without a final newline. The intervening comment isn't data.
  message_response("Hello, world!").sub(',"delta":', ",\r\n: heartbeat\r\ndata:\"delta\":").strip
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

def round_limit_call_response(request_number)
  sse(
    {type: "response.output_item.done",
     item: {type: "function_call", call_id: "call_round_#{request_number}",
            name: "missing_tool", arguments: "{}"}},
    completed
  )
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
  when "sub-agent" then [200, "OK", "text/event-stream", sub_agent_response(request_number)]
  when "sub-agent-interrupt"
    body = request_number.zero? ? sub_agent_call_response(task: "Run a long command") : long_command_call_response
    [200, "OK", "text/event-stream", body]
  when "text" then [200, "OK", "text/event-stream", text_response]
  when "ipv6-host" then [200, "OK", "text/event-stream", message_response("Hello over IPv6")]
  when "hostname-v4", "hostname-v6" then [200, "OK", "text/event-stream", message_response("Hello by name")]
  when "effort" then [200, "OK", "text/event-stream", text_response]
  when "effort-env" then [200, "OK", "text/event-stream", text_response]
  when "effort-persistent" then [200, "OK", "text/event-stream", text_response]
  when "effort-ultra" then [200, "OK", "text/event-stream", text_response]
  when "agents-md", "agents-md-override"
    [200, "OK", "text/event-stream", message_response("Instructions received")]
  when "paste" then [200, "OK", "text/event-stream", message_response("Paste received")]
  when "invisible-paste"
    [200, "OK", "text/event-stream", message_response("Invisible paste received")]
  when "invisible-paste-edited"
    [200, "OK", "text/event-stream", message_response("Edited paste received")]
  when "keybindings" then [200, "OK", "text/event-stream", message_response("Keys received")]
  when "slash-commands"
    case request_number
    when 7 then [200, "OK", "text/event-stream", question_call_response("call_ask", QUESTIONS)]
    when 9 then [200, "OK", "text/event-stream", question_call_response("call_ask_again", DISMISSED_QUESTIONS)]
    else
      text = request_number == 4 ? "Third turn summary" : "Command test reply"
      [200, "OK", "text/event-stream", message_response(text, input_tokens: 120_000)]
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
  when "tool-round-limit"
    body = request_number <= TOOL_ROUND_LIMIT ? round_limit_call_response(request_number) :
                                                message_response("Continued after tool round limit")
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
    text = request_number.zero? ? "The seed established compactable state." :
                                  "Continued from compacted state"
    [200, "OK", "text/event-stream", message_response(text)]
  when "default-model"
    [200, "OK", "text/event-stream", message_response("Hello from the default model!")]
  when "context-error-retry"
    case request_number
    when 0
      [400, "Bad Request", "application/json",
       JSON.generate(error: {message: "Your input exceeds the context window of this model"})]
    when 1
      [200, "OK", "text/event-stream", message_response("Recovered context summary")]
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
      auto_compact_token_limit: nil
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
      auto_compact_token_limit: nil
    },
    {
      slug: "gpt-6-sol",
      context_window: 400_000,
      max_context_window: 400_000,
      effective_context_window_percent: 95,
      auto_compact_token_limit: nil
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
  # The framing header must still be recognized when it spans several reads.
  padding = content_type == "application/json" ? " " * 8192 : ""
  socket.write(
    "HTTP/1.1 #{status} #{reason}\r\n" \
    "Content-Type: #{content_type}\r\n" \
    "Connection: close\r\n" \
    "Transfer-Encoding: #{padding}Chunked\r\n\r\n#{chunks.join}0\r\n\r\n"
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

abort "usage: mock-server.rb SCENARIO PORT_FILE REQUEST_DIR" unless ARGV.length == 3

scenario, port_file, request_directory = ARGV
expected_requests = if %w[context-error-retry hooks keybindings steer background-serve rate-limit crash].include?(scenario)
                      3
                    elsif %w[remote-503 tool-write-retry].include?(scenario)
                      4
                    elsif %w[interrupt-retry hook-deny hook-steer hook-timeout hook-safety hook-free-read].include?(scenario)
                      2
                    elsif scenario == "slash-commands"
                      13
                    elsif %w[background receipt].include?(scenario)
                      4
                    elsif scenario == "background-prompt"
                      100
                    elsif scenario == "workspace-snapshots"
                      6
                    elsif scenario == "sub-agent"
                      5
                    elsif scenario == "tool-round-limit"
                      TOOL_ROUND_LIMIT + 2
                    elsif scenario == "sub-agent-interrupt"
                      2
                    elsif %w[tool-write tool-edit tool-shell-env tool-bash-denied tool-bash-denied-args tool-timeout tool-timeout-batch tool-finish-order tool-read-binary compaction-resume incomplete-output interrupt-output interrupt-tool unfinished].include?(scenario)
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
  answers_left = scenario == "login-shared" ? 2 : 1
  renewals = 0
  loop do
    socket = server.accept
    request_line, headers, _body, payload = read_request(socket)
    if request_line == "POST /oauth/token HTTP/1.1"
      if scenario == "login-ended" || scenario == "login-oversized"
        if scenario == "login-oversized"
          send_response(socket, 200, "OK", "application/json", JSON.generate(access_token: "x" * (1024 * 1024)))
        else
          send_response(socket, 400, "Bad Request", "application/json",
                        JSON.generate(error: "invalid_grant", error_description: "Log in again"))
        end
        renewals += 1
        socket.close
        return if renewals == 2 # One for the models request, one for the turn.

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
    break if answers_left.zero?
  end
  assert(valid.empty?, "the login was not renewed")
end

# Exercise the subscription wire protocol without using a real account. State
# and PKCE challenge come from the authorization URL printed by the CLI.
def anthropic_token(socket, scenario, payload, directory)
  assert(payload.fetch("client_id") == "9d1c250a-e61b-44d9-88ed-5944d1962f5e", "wrong client")
  if scenario == "anthropic-login"
    require "digest"
    grant = JSON.parse(File.read(File.join(directory, "grant")))
    challenge = [Digest::SHA256.digest(payload.fetch("code_verifier"))].pack("m0").tr("+/", "-_").delete("=")
    assert(payload["grant_type"] == "authorization_code" && payload["code"] == "test+code" &&
           payload["state"] == grant["state"] && payload["redirect_uri"] == grant["redirect_uri"] &&
           challenge == grant["code_challenge"], "invalid browser grant")
    token = "expired"
  else
    expected = scenario == "anthropic-selector-renew" ? "renewed" : "expired"
    assert(payload["grant_type"] == "refresh_token" && payload["refresh_token"] == "refresh-#{expected}", "wrong refresh grant")
    token = scenario == "anthropic-selector-renew" ? "rotated" : "renewed"
  end
  send_response(socket, 200, "OK", "application/json",
                JSON.generate(access_token: token, refresh_token: "refresh-#{token}", expires_in: 3600))
end

def anthropic_reply(text, reason = "end_turn")
  sse({type: "message_start", message: {usage: {input_tokens: 11, cache_creation_input_tokens: 4, cache_read_input_tokens: 25}}},
      {type: "content_block_start", index: 0, content_block: {type: "text", text: ""}},
      {type: "content_block_delta", index: 0, delta: {type: "text_delta", text: text}},
      {type: "content_block_stop", index: 0},
      {type: "message_delta", delta: {stop_reason: reason}, usage: {output_tokens: 7}},
      {type: "message_stop"})
end

def anthropic_tools
  events = [{type: "message_start", message: {usage: {input_tokens: 12}}},
            {type: "content_block_start", index: 0, content_block: {type: "thinking", thinking: ""}},
            {type: "content_block_delta", index: 0, delta: {type: "thinking_delta", thinking: "private"}},
            {type: "content_block_delta", index: 0, delta: {type: "signature_delta", signature: "signed"}},
            {type: "content_block_stop", index: 0},
            {type: "content_block_start", index: 1, content_block: {type: "redacted_thinking", data: "opaque"}},
            {type: "content_block_stop", index: 1}]
  [2, 3].each do |i|
    events << {type: "content_block_start", index: i, content_block: {type: "tool_use", id: "tool#{i}", name: "Read", input: {}}}
    ["{\n  \"pa", 'th": "fi\u0078ture",', "\n  \"offset\": 0, \"limit\": 32\n}\n"].each do |part|
      events << {type: "content_block_delta", index: i, delta: {type: "input_json_delta", partial_json: part}}
    end
    events << {type: "content_block_stop", index: i}
  end
  sse(*events, {type: "message_delta", delta: {stop_reason: "tool_use"}, usage: {output_tokens: 3}}, {type: "message_stop"})
end

# Independent XXH64 check of the parsed, re-serialized request. Subscription
# bodies (including Pi Black's test vector below) always exceed one stripe.
def anthropic_checksum(payload)
  bytes = JSON.generate(payload.merge("model" => "").reject { |k, _| k == "max_tokens" }).b
  mask = (1 << 64) - 1
  rot = ->(n, bits) { n &= mask; ((n << bits) | (n >> (64 - bits))) & mask }
  p1, p2, p3, p4, p5 = [11400714785074694791, 14029467366897019727, 1609587929392839161,
                         9650029242287828579, 2870177450012600261]
  mix = ->(a, word) { rot.call(a + word * p2, 31) * p1 & mask }
  lanes = [p1 + p2, p2, 0, -p1].map { |v| v + 0x4d659218e32a3268 }
  words = bytes.unpack("Q<*")
  stripes = words.length / 4 * 4
  words.first(stripes).each_with_index { |w, i| lanes[i % 4] = mix.call(lanes[i % 4], w) }
  h = lanes.zip([1, 7, 12, 18]).sum { |v, shift| rot.call(v, shift) }
  lanes.each { |v| h = ((h ^ mix.call(0, v)) * p1 + p4) & mask }
  h += bytes.bytesize
  words.drop(stripes).each { |w| h = rot.call(h ^ mix.call(0, w), 27) * p1 + p4 }
  tail = bytes.byteslice(words.length * 8..)
  if tail.size >= 4
    h = rot.call(h ^ (tail.unpack1("L<") * p1), 23) * p2 + p3
    tail = tail.byteslice(4..)
  end
  tail.each_byte { |v| h = rot.call(h ^ (v * p5), 11) * p1 }
  h &= mask
  h = (h ^ (h >> 33)) * p2 & mask
  h = (h ^ (h >> 29)) * p3 & mask
  format("%05x", (h ^ (h >> 32)) & 0xfffff)
end

def anthropic_selector(server, scenario, token)
  socket = server.accept
  line, headers, body = read_request(socket)
  assert(line == "GET /api/model_selector/cc HTTP/1.1" && body.empty?, "wrong selector request: #{line}")
  assert(headers["authorization"] == "Bearer #{token}" && headers["accept"] == "application/json" &&
         headers["anthropic-client-platform"] == "claude_code_cli" && headers["anthropic-version"] == "2023-06-01" &&
         headers["anthropic-beta"] == "oauth-2025-04-20" && !headers.key?("chatgpt-account-id") &&
         !headers.key?("originator"), "wrong selector headers")
  if scenario == "anthropic-selector-renew" && token == "renewed"
    send_response(socket, 401, "Unauthorized", "application/json", "{}")
    return
  end
  if scenario == "anthropic-offline"
    send_response(socket, 503, "Unavailable", "application/json", "{}")
    return
  end

  runtime = {max_input_tokens: 1_000_000, effort_levels: %w[low medium high xhigh max]}
  models = [{id: "claude-sonnet-5-6", runtime: runtime},
            {id: "claude-opus-5-9", runtime: runtime},
            {id: "claude-opus-7", runtime: runtime, disabled: true},
            {id: "claude-opus-8", runtime: {max_input_tokens: 0}},
            {id: "claude-opus-5-9", runtime: runtime},
            {id: "claude-opus-5-10", runtime: runtime},
            {id: "claude-opus-4-6", runtime: runtime.merge(effort_levels: ["low", "medium", {id: "high"}, "max"])},
            {id: "claude-haiku-4-5-20251001", runtime: {max_input_tokens: 200_000, effort_levels: []}}]
  # The saved conversation must keep its model when the catalog changes.
  models << {id: "claude-opus-6", runtime: runtime} if scenario == "anthropic-resume"
  models.reject! { |m| m[:id].start_with?("claude-opus-") } if scenario == "anthropic-sonnet"
  surfaces = [{id: "chat", models: [{id: "claude-opus-8", runtime: runtime}]}, {id: "cc", models: models}]
  surfaces.pop if scenario == "anthropic-missing"
  send_response(socket, 200, "OK", "application/json", JSON.generate(model_selector_config: surfaces))
ensure
  socket&.close
end

def validate_anthropic!(line, headers, payload, ids, scenario)
  assert(line == "POST /v1/messages?beta=true HTTP/1.1", "not a Messages request: #{line}")
  assert(headers["anthropic-version"] == "2023-06-01" && headers["anthropic-beta"].include?("oauth-2025-04-20") &&
         headers["x-app"] == "cli" && headers["user-agent"] == "claude-cli/2.1.332 (external, sdk-cli)", "subscription headers")
  assert(!headers.key?("chatgpt-account-id") && !headers.key?("x-api-key"), "wrong authentication scheme")
  request = headers.fetch("x-client-request-id")
  assert(request.size == 36 && !ids.include?(request), "missing or reused request id")
  ids << request
  assert(headers.fetch("x-claude-code-session-id").size == 36, "missing session id")
  model, effort = {"anthropic-offline" => %w[claude-opus-5-6 medium],
                   "anthropic-missing" => %w[claude-opus-5-6 medium],
                   "anthropic-picker" => ids.size == 1 ? %w[claude-opus-5-10 high] : ["claude-haiku-4-5-20251001", nil],
                   "anthropic-explicit" => %w[claude-opus-4-6 high],
                   "anthropic-sonnet" => %w[claude-sonnet-5-6 max]}.fetch(scenario, %w[claude-opus-5-10 medium])
  assert(payload.fetch("stream") && payload.fetch("model") == model && payload.fetch("max_tokens").positive?, "model")
  if effort
    assert(payload.dig("thinking", "type") == "adaptive" && payload.dig("output_config", "effort") == effort, "thinking")
  else
    assert(!payload.key?("thinking") && !payload.key?("output_config"), "unsupported thinking")
  end
  assert(payload.dig("system", 1, "text") == "You are a Claude agent, built on Anthropic's Claude Agent SDK.", "system order")
  guidance = payload.dig("system", 2, "text")
  assert(guidance.include?("You are MicroCodex") && guidance.include?("CLAUDE.md") &&
         guidance.include?("$CLAUDE_CONFIG_DIR") && !guidance.include?("$CODEX_HOME") &&
         !guidance.include?("AGENTS."), "wrong Claude repository guidance")
  assert(!payload.to_s.include?("OpenAI only"), "read global instructions from CODEX_HOME")
  assert(!payload.key?("metadata"), "unexpected installation identity")
  require "digest"
  prompt = payload.dig("messages", 0, "content", 0, "text")
  units = prompt.encode("UTF-16LE").unpack("v*")
  selected = units.values_at(4, 7, 20).map { |u| u || 48 }.pack("v*").encode("UTF-8", "UTF-16LE", invalid: :replace)
  suffix = Digest::SHA256.hexdigest("59cf53e54c78#{selected}2.1.332")[0, 3]
  prefix = "x-anthropic-billing-header: cc_version=2.1.332.#{suffix}; cc_entrypoint=sdk-cli; cch="
  billing = payload.dig("system", 0, "text")
  system = payload.fetch("system").dup
  system[0] = {"type" => "text", "text" => "#{prefix}00000;"}
  checksum = anthropic_checksum(payload.merge("system" => system))
  assert(billing == "#{prefix}#{checksum};", "wrong billing: #{billing}, expected #{prefix}#{checksum};")
  return unless payload.key?("tools")
  tool = payload.fetch("tools").find { |entry| entry["name"] == "Read" }
  assert(tool.dig("input_schema", "type") == "object" && !tool.key?("parameters"), "tool schema")
end

def serve_anthropic(server, scenario, directory)
  # Pi Black's normalized-body compatibility vector, independent of our encoder.
  vector = {"model" => "claude-opus-5", "messages" => [{role: "user", content: "A"}], "max_tokens" => 64000,
            "stream" => true, "system" => [{type: "text", text: "x-anthropic-billing-header: cc_version=2.1.224.000; cc_entrypoint=sdk-cli; cch=00000;"}]}
  assert(anthropic_checksum(vector) == "7ba34", "incorrect checksum fixture")
  token = "renewed"
  if scenario == "anthropic-selector-renew"
    anthropic_selector(server, scenario, token)
    socket = server.accept
    line, _headers, _body, payload = read_request(socket)
    assert(line == "POST /oauth/token HTTP/1.1", "selector did not trigger a refresh")
    anthropic_token(socket, scenario, payload, directory)
    socket.close
    token = "rotated"
  end
  anthropic_selector(server, scenario, scenario == "anthropic-tools" ? "expired" : token) unless scenario == "anthropic-login"
  return if %w[anthropic-invalid-effort anthropic-hooks].include?(scenario) # Discovery only.
  ids = []
  count = {"anthropic-tools" => 5, "anthropic-compact" => 2, "anthropic-parallel" => 2,
           "anthropic-usage" => 2, "anthropic-picker" => 2}.fetch(scenario, 1)
  count.times do |index|
    socket = server.accept
    line, headers, _body, payload = read_request(socket)
    if line == "POST /oauth/token HTTP/1.1"
      anthropic_token(socket, scenario, payload, directory)
      next
    end
    validate_anthropic!(line, headers, payload, ids, scenario)
    if scenario == "anthropic-tools" && index.zero?
      assert(headers["authorization"] == "Bearer expired", "wrong initial credentials")
      send_response(socket, 401, "Unauthorized", "application/json", "{}")
      next
    end
    assert(headers["authorization"] == "Bearer #{token}", "wrong access token")
    messages = payload.fetch("messages")
    case scenario
    when "anthropic-default-model"
      assert(messages.last.dig("content", 0, "text") == "Say hello with the default model", "wrong default prompt")
      send_response(socket, 200, "OK", "text/event-stream", anthropic_reply("Hello from the default model!"))
      next
    when "anthropic-explicit"
      content = messages.first.fetch("content")
      text = content.first.fetch("text")
      root = text[/\nInstructions for (.+):\n\nClaude root/, 1]
      assert(text == "# CLAUDE.md instructions\n\n<INSTRUCTIONS>\nClaude global.\n\n" \
                     "Instructions for #{root}:\n\nClaude root.\n\n" \
                     "Instructions for #{root}/a:\n\nClaude nested.\n</INSTRUCTIONS>", "wrong Claude instructions")
      assert(content.length == 2 && content.last.fetch("text") == "Test", "wrong prompt after Claude instructions")
      send_response(socket, 200, "OK", "text/event-stream", anthropic_reply("Done"))
      next
    when "anthropic-offline", "anthropic-missing", "anthropic-picker", "anthropic-sonnet", "anthropic-selector-renew"
      send_response(socket, 200, "OK", "text/event-stream", anthropic_reply("Done"))
      next
    when "anthropic-usage"
      if index.zero?
        # Missing command: a tool error. Nested names also verify that only
        # the top-level model and max_tokens are normalized for the checksum.
        stream = sse({type: "message_start", message: {usage: {input_tokens: 1, output_tokens: 1}}},
                     {type: "content_block_start", index: 0, content_block: {type: "tool_use", id: "bad", name: "Bash",
                       input: {model: "nested cch=00000", max_tokens: 7}}},
                     {type: "content_block_stop", index: 0},
                     {type: "message_delta", delta: {}, usage: {input_tokens: 12, output_tokens: 2}},
                     {type: "message_delta", delta: {stop_reason: "tool_use"}, usage: {output_tokens: 3}},
                     {type: "message_stop"})
      else
        result = messages.last.fetch("content").first
        assert(result["tool_use_id"] == "bad" && result["is_error"], "failed tool not marked as an error")
        stream = anthropic_reply("Done")
      end
      send_response(socket, 200, "OK", "text/event-stream", stream)
      next
    when "anthropic-limit"
      stream = sse({type: "message_start", message: {usage: {input_tokens: 9}}},
                   {type: "content_block_start", index: 0, content_block: {type: "text", text: "Partial answer\n"}},
                   {type: "content_block_stop", index: 0},
                   {type: "content_block_start", index: 1, content_block: {type: "tool_use", id: "cut", name: "Read", input: {}}},
                   {type: "content_block_delta", index: 1, delta: {type: "input_json_delta", partial_json: '{"path":'}},
                   {type: "content_block_stop", index: 1},
                   {type: "message_delta", delta: {stop_reason: "max_tokens"}, usage: {output_tokens: 8}},
                   {type: "message_stop"})
      send_response(socket, 200, "OK", "text/event-stream", stream)
      next
    when "anthropic-recover"
      assert(messages[-2] == {"role" => "assistant", "content" => [{"type" => "text", "text" => "Partial answer\n"}]},
             "partial answer missing or included a truncated tool")
      assert(messages.last.dig("content", 0, "text").include?("<turn_aborted>") &&
             messages.last.dig("content", 1, "text") == "Finish", "missing interruption or continuation")
      send_response(socket, 200, "OK", "text/event-stream", anthropic_reply("Finished"))
      next
    when "anthropic-parallel"
      if index.zero?
        send_chunked_response(socket, 200, "OK", "text/event-stream", anthropic_tools)
        next
      end
    end
    if scenario == "anthropic-tools" && index == 2
      assert(payload.dig("system", 2, "text").include?("Anthropic skill"), "missing Claude skill")
      assert(messages.dig(0, "content", 0, "text") == "Test🧩 漢 cch=00000", "placeholder in user input changed")
      send_chunked_response(socket, 200, "OK", "text/event-stream", anthropic_tools)
      next
    end
    if scenario == "anthropic-compact" && index == 1
      assert(messages.first.to_s.include?("<conversation_summary>") && messages.last.to_s.include?("Compact now"), "summary replay")
      reply = "Compacted"
    else
      blocks = messages.fetch(1).fetch("content")
      assert(blocks.first == {"type" => "thinking", "thinking" => "private", "signature" => "signed"} &&
             blocks[1]["data"] == "opaque" && blocks[2]["name"] == "Read", "signed thinking or call lost")
      results = messages.fetch(2).fetch("content")
      assert(results.map { |r| r["tool_use_id"] } == %w[tool2 tool3] &&
             results.all? { |r| r["type"] == "tool_result" && r["content"] == "cch=00000" }, "tool results")
      case scenario
      when "anthropic-tools", "anthropic-parallel"
        if index == 3
          send_response(socket, 529, "Overloaded", "application/json", "{}")
          next
        end
        reply = "Read both"
      when "anthropic-resume"
        assert(messages.last.to_s.include?("Continue now"), "missing followup")
        reply = "Resumed"
      when "anthropic-compact"
        assert(!payload.key?("tools") && messages.last.to_s.include?("summary only"), "bad summary request")
        reply = "Short summary"
      end
    end
    send_response(socket, 200, "OK", "text/event-stream", anthropic_reply(reply))
  ensure
    socket&.close
  end
end

if scenario.start_with?("login-", "anthropic-")
  begin
    Timeout.timeout(REQUEST_TIMEOUT) do
      if scenario.start_with?("anthropic-")
        serve_anthropic(server, scenario, request_directory)
      else
        serve_login(server, scenario)
      end
    end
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
        assert(!models_requested || scenario.start_with?("sub-agent", "crash"), "models endpoint was queried more than once")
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
      elsif scenario == "stream-drop" && request_number.zero?
        # Declare more bytes than sent, then drop the connection: the client
        # must treat this as a transport failure and abort the turn without
        # retrying.
        partial = sse(type: "response.output_text.delta", delta: "Partial then drop\n")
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
          reply = response_for(scenario, request_number)
          send_response(socket, *reply) if reply
        end
        expected_requests = 0 if scenario == "background-prompt" && !BACKGROUND_STARTED.empty?
        if scenario == "interrupt-retry" && request_number == 1
          File.write(File.join(request_directory, "interrupt-ready"), "ready\n")
        elsif scenario == "interrupt-tool" && request_number.zero?
          sleep 0.1
          File.write(File.join(request_directory, "interrupt-ready"), "ready\n")
        elsif scenario == "incomplete-output" && request_number.zero?
          File.write(File.join(request_directory, "incomplete-ready"), "ready\n")
        elsif scenario == "tool-round-limit" && request_number == TOOL_ROUND_LIMIT
          File.write(File.join(request_directory, "limit-ready"), "ready\n")
        elsif scenario == "tool-round-limit" && request_number == TOOL_ROUND_LIMIT + 1
          File.write(File.join(request_directory, "continued"), "continued\n")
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
