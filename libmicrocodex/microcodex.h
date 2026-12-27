/* SPDX-FileCopyrightText: 2026 Paolo Anzani
 * SPDX-License-Identifier: Apache-2.0
 *
 * The C API of libmicrocodex: an AI agent inside your own program.
 *
 *     char* error = NULL;
 *     microcodex_config* config = microcodex_config_new();
 *     microcodex_agent* agent = microcodex_agent_new(config, NULL, NULL, &error);
 *     char* answer = agent ? microcodex_agent_send(agent, "Say hello", &error) : NULL;
 *     puts(answer ? answer : error);
 *     microcodex_string_free(answer);
 *     microcodex_string_free(error);
 *     microcodex_agent_free(agent);
 *     microcodex_config_free(config);
 *
 * Rules that hold everywhere:
 *
 * - Strings are UTF-8 and end with a null byte. The library copies the ones it
 *   gets. Free the `char*` ones it returns with microcodex_string_free(); the
 *   `const char*` ones belong to the library.
 * - A function that can fail takes `error`. It returns NULL or false and sets
 *   *error to a message for the user, which you free. `error` can be NULL.
 * - A process can have any number of agents. They share the process's working
 *   directory and environment, and the login in $CODEX_HOME or ~/.codex.
 * - The library installs no signal handlers and prints nothing.
 */

#ifndef MICROCODEX_H
#define MICROCODEX_H

/* This header is C, which the checks for C++ do not expect. */
/* NOLINTBEGIN */

#include <stdbool.h>

#if defined(__GNUC__)
#define MICROCODEX_API __attribute__((visibility("default")))
#else
#define MICROCODEX_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Accepts NULL, like every function here whose name ends in _free. */
MICROCODEX_API void microcodex_string_free(char* string);

/* --- Login ---------------------------------------------------------------- */

/* Whether a login is saved, by this library, microcodex or Codex. */
MICROCODEX_API bool microcodex_logged_in(void);

typedef struct microcodex_login microcodex_login;

/* Starts a login with ChatGPT. The user opens microcodex_login_url() in a
 * browser on this computer. */
MICROCODEX_API microcodex_login* microcodex_login_start(char** error);
MICROCODEX_API const char* microcodex_login_url(const microcodex_login* login);
/* Blocks until the user has logged in, for at most five minutes, and saves the
 * login. Call it once. */
MICROCODEX_API bool microcodex_login_finish(microcodex_login* login, char** error);
MICROCODEX_API void microcodex_login_free(microcodex_login* login);

/* --- Tools ---------------------------------------------------------------- */

/* One call of your tool. It is valid until the callback returns. */
typedef struct microcodex_tool_call microcodex_tool_call;

/* The arguments: a JSON object that should match the tool's parameters. */
MICROCODEX_API const char* microcodex_tool_call_arguments(const microcodex_tool_call* call);
/* Whether the call was interrupted or took too long. A slow tool should ask
 * now and then, and return early. */
MICROCODEX_API bool microcodex_tool_call_stopped(const microcodex_tool_call* call);
/* Sets what the model gets back: an output, or an error it can react to. A
 * call without either is an error. */
MICROCODEX_API void microcodex_tool_call_succeed(microcodex_tool_call* call, const char* output);
MICROCODEX_API void microcodex_tool_call_fail(microcodex_tool_call* call, const char* message);

/* Runs on a thread of its own, at the same time as other calls. A call that
 * does not return within two minutes is given up, but its thread still runs:
 * `context` must stay valid until every callback has returned. */
typedef void (*microcodex_tool_callback)(void* context, microcodex_tool_call* call);

/* --- Configuration -------------------------------------------------------- */

/* What an agent starts with. It can make any number of agents, which do not
 * change with it afterwards. */
typedef struct microcodex_config microcodex_config;

/* An agent that can only talk: it has no instructions and no tools, and nothing
 * it says is saved. */
MICROCODEX_API microcodex_config* microcodex_config_new(void);
MICROCODEX_API void microcodex_config_free(microcodex_config* config);

MICROCODEX_API void microcodex_config_set_instructions(microcodex_config* config, const char* instructions);
MICROCODEX_API void microcodex_config_set_model(microcodex_config* config, const char* model);
/* One of the values `microcodex --help` lists, such as "low" or "high". */
MICROCODEX_API bool microcodex_config_set_reasoning_effort(microcodex_config* config, const char* effort, char** error);
/* Fast mode answers faster and can use more of the user's plan. Until it is set,
 * each model has its own default. A model without a fast mode ignores it. */
MICROCODEX_API void microcodex_config_set_fast_mode(microcodex_config* config, bool on);
/* Uses these instead of the saved login. `account_id` can be NULL. */
MICROCODEX_API void microcodex_config_set_credentials(microcodex_config* config, const char* access_token,
                                                      const char* account_id);
/* Sends requests to another server that has the same API. */
MICROCODEX_API void microcodex_config_set_endpoint(microcodex_config* config, const char* url);

/* Adds a tool the model can call. `parameters` is the JSON Schema of the
 * object with its arguments. */
MICROCODEX_API bool microcodex_config_add_tool(microcodex_config* config, const char* name, const char* description,
                                               const char* parameters, microcodex_tool_callback callback, void* context,
                                               char** error);
/* Makes it the coding agent that microcodex is: it reads and writes files and
 * runs shell commands, with the permissions of your process and without asking.
 * It also gets microcodex's instructions, unless you set your own, and the
 * user's skills, AGENTS.md files and trusted command hooks.
 * `sub_agent_program` is the path of a microcodex executable, for the tool that
 * starts sub-agents; NULL leaves that tool out. */
MICROCODEX_API void microcodex_config_use_coding_tools(microcodex_config* config, const char* sub_agent_program);

/* Saves the conversations, so that they can be resumed, also by microcodex. */
MICROCODEX_API void microcodex_config_save_conversations(microcodex_config* config);
/* Continues a saved conversation, and saves what follows in it. */
MICROCODEX_API void microcodex_config_resume(microcodex_config* config, const char* conversation_id);

/* --- Agent ---------------------------------------------------------------- */

typedef enum microcodex_event_type {
    MICROCODEX_EVENT_TURN_STARTED = 0,
    /* text: the next piece of the answer. */
    MICROCODEX_EVENT_TEXT_DELTA = 1,
    /* text: the arguments, as JSON. */
    MICROCODEX_EVENT_TOOL_STARTED = 2,
    /* text: the output. */
    MICROCODEX_EVENT_TOOL_FINISHED = 3,
    /* text: the whole answer. */
    MICROCODEX_EVENT_TURN_COMPLETED = 4,
    /* text: why. What was said so far stays in the conversation. */
    MICROCODEX_EVENT_TURN_INTERRUPTED = 5,
    /* text: what went wrong. The turn is not in the conversation. */
    MICROCODEX_EVENT_ERROR = 6,
    /* text: a message for the user, from a hook or the library. */
    MICROCODEX_EVENT_NOTICE = 7,
    /* text: a message of microcodex_agent_steer() that the model now has. */
    MICROCODEX_EVENT_USER_MESSAGE = 8
} microcodex_event_type;

/* Strings that do not apply are empty, never NULL. Later versions can add
 * members at the end, and types, so ignore the ones you do not know. */
typedef struct microcodex_event {
    microcodex_event_type type;
    const char* text;
    const char* turn_id;
    /* Only for tool events. */
    const char* call_id;
    const char* tool_name;
    /* Only for MICROCODEX_EVENT_TOOL_FINISHED. */
    bool succeeded;
} microcodex_event;

/* The event is valid until the callback returns. Callbacks come from the thread
 * in microcodex_agent_new() or microcodex_agent_send(), one at a time. */
typedef void (*microcodex_event_callback)(void* context, const microcodex_event* event);

typedef struct microcodex_agent microcodex_agent;

/* Asks the server for its models, so it can block for a while. When only that
 * fails, a notice says so, and the agent works with built-in limits. `on_event`
 * can be NULL. */
MICROCODEX_API microcodex_agent* microcodex_agent_new(const microcodex_config* config,
                                                      microcodex_event_callback on_event, void* context, char** error);
/* Stops the agent's background commands. Only call it once no other function
 * is using the agent. */
MICROCODEX_API void microcodex_agent_free(microcodex_agent* agent);

/* Sends a message and blocks until the model has answered it, which includes
 * its tool calls. Returns the answer. One thread at a time can send. */
MICROCODEX_API char* microcodex_agent_send(microcodex_agent* agent, const char* message, char** error);

/* These two are for other threads, while microcodex_agent_send() runs. */

/* Gives the model another message after its current tool calls. Returns false
 * when nothing runs that could read it; send it instead. */
MICROCODEX_API bool microcodex_agent_steer(microcodex_agent* agent, const char* message);
/* Ends the running turn, so that microcodex_agent_send() returns an error. When
 * a message of microcodex_agent_steer() was still unread, it is answered first,
 * and its answer returned. */
MICROCODEX_API void microcodex_agent_interrupt(microcodex_agent* agent);

/* These fail while microcodex_agent_send() runs. */

MICROCODEX_API bool microcodex_agent_set_model(microcodex_agent* agent, const char* model, char** error);
MICROCODEX_API bool microcodex_agent_set_reasoning_effort(microcodex_agent* agent, const char* effort, char** error);
/* Also fails when it is turned on for a model without a fast mode. */
MICROCODEX_API bool microcodex_agent_set_fast_mode(microcodex_agent* agent, bool on, char** error);
/* Forgets the conversation. The next message starts a new one. */
MICROCODEX_API bool microcodex_agent_reset(microcodex_agent* agent, char** error);

/* The ID for microcodex_config_resume(). NULL before the first message, and
 * without microcodex_config_save_conversations(). */
MICROCODEX_API char* microcodex_agent_conversation_id(const microcodex_agent* agent);

#ifdef __cplusplus
}
#endif

/* NOLINTEND */

#endif
