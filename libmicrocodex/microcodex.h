/* SPDX-FileCopyrightText: 2026 Paolo Anzani
 * SPDX-License-Identifier: Apache-2.0
 *
 * The API of libmicrocodex: an AI agent inside your own program. It is the only
 * one, and microcodex itself, in app/, is built on it, so your program can do
 * everything that microcodex does.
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
 * - A struct that a function returns, such as a microcodex_status, holds its own
 *   strings and lists. Free it with the _free() function of its name.
 * - A process can have any number of agents. They share the process's working
 *   directory and environment, and the login in $CODEX_HOME or ~/.codex.
 * - The library installs no signal handlers and prints nothing.
 */

#ifndef MICROCODEX_H
#define MICROCODEX_H

/* This header is C, which the checks for C++ do not expect. */
/* NOLINTBEGIN */

#include <stdbool.h>
#include <stddef.h>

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

/* Whether a login is saved, by this library, microcodex or Codex. Without one
 * it returns false, and only sets *error when the login could not be read. */
MICROCODEX_API bool microcodex_logged_in(char** error);
/* Deletes the saved login. `was_logged_in` can be NULL. */
MICROCODEX_API bool microcodex_logout(bool* was_logged_in, char** error);

typedef struct microcodex_login microcodex_login;

/* Starts a login with ChatGPT. The user opens microcodex_login_url() in a
 * browser on this computer. */
MICROCODEX_API microcodex_login* microcodex_login_start(char** error);
/* Starts a login that also works when the browser is on another computer: the
 * user opens microcodex_login_url() and types microcodex_login_code() there. */
MICROCODEX_API microcodex_login* microcodex_login_start_device(char** error);
MICROCODEX_API const char* microcodex_login_url(const microcodex_login* login);
/* The one-time code to type, or NULL when the login needs none. */
MICROCODEX_API const char* microcodex_login_code(const microcodex_login* login);
/* The port on this computer that the browser reports to, or 0 when there is none. */
MICROCODEX_API int microcodex_login_port(const microcodex_login* login);
/* Blocks until the user has logged in, for at most five minutes, or fifteen with
 * a code, and saves the login. Call it once. */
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
/* The one that was set, or the default. Valid until the next is set. */
MICROCODEX_API const char* microcodex_config_model(const microcodex_config* config);
/* The efforts a model can think with, such as "low", "medium" and "high",
 * separated by ", ". */
MICROCODEX_API const char* microcodex_reasoning_efforts(void);
MICROCODEX_API bool microcodex_config_set_reasoning_effort(microcodex_config* config, const char* effort, char** error);
/* Fast mode answers faster and can use more of the user's plan. Until it is set,
 * each model has its own default. A model without a fast mode ignores it. */
MICROCODEX_API void microcodex_config_set_fast_mode(microcodex_config* config, bool on);
/* The context window in tokens for every model, up to its maximum. Zero is each
 * model's default. */
MICROCODEX_API void microcodex_config_set_context_window(microcodex_config* config, size_t tokens);
/* The size of the context at which its start is summarized, for every model. Zero
 * turns that off. Until it is set, each model has its own. */
MICROCODEX_API void microcodex_config_set_compact_at(microcodex_config* config, size_t tokens);
/* How many tokens of the user's messages a summary keeps word for word. */
MICROCODEX_API void microcodex_config_set_retained_context(microcodex_config* config, size_t tokens);
/* The time limit of a call of a tool that has none of its own. Zero is no limit.
 * Fails for more than a year. The default is 120 seconds. */
MICROCODEX_API bool microcodex_config_set_tool_timeout(microcodex_config* config, size_t seconds, char** error);
/* Uses these instead of the saved login. `account_id` can be NULL. */
MICROCODEX_API void microcodex_config_set_credentials(microcodex_config* config, const char* access_token,
                                                      const char* account_id);
/* Sends requests to another server that has the same API. */
MICROCODEX_API void microcodex_config_set_endpoint(microcodex_config* config, const char* url);
/* Asks the server for its models now, for every agent made with `config`, so set
 * the endpoint and the credentials first. Without this call, each agent asks when
 * it is made. After an error the agents work with built-in limits. */
MICROCODEX_API bool microcodex_config_load_models(microcodex_config* config, char** error);
/* Whether an agent made with `config` starts in fast mode. False when the models
 * are not loaded. */
MICROCODEX_API bool microcodex_config_uses_fast_mode(const microcodex_config* config);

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
/* Continues a saved conversation, and saves what follows in it. The model stays
 * that of `config`; microcodex_conversations_find() has the conversation's own. */
MICROCODEX_API void microcodex_config_resume(microcodex_config* config, const char* conversation_id);
/* Saves the files of a git work tree before each turn of a saved conversation,
 * so that /rewind and /fork can bring them back. */
MICROCODEX_API void microcodex_config_save_snapshots(microcodex_config* config);
/* Tells a coding agent that it gets a single message, so that it does not leave
 * work for a later turn. */
MICROCODEX_API void microcodex_config_set_one_shot(microcodex_config* config);
/* For a program that is itself the `sub_agent_program` of another agent, which
 * sets MICROCODEX_SUB_AGENT=1: its conversations are not offered to the user. */
MICROCODEX_API void microcodex_config_set_sub_agent(microcodex_config* config);

/* --- Saved conversations -------------------------------------------------- */

typedef struct microcodex_conversation {
    const char* id;
    /* As in 2026-01-31T12:00:00Z. */
    const char* created_at;
    const char* model;
    const char* working_directory;
} microcodex_conversation;

typedef struct microcodex_conversations {
    const microcodex_conversation* items;
    size_t count;
} microcodex_conversations;

/* Every saved conversation, newest first. With `here`, only those that the user
 * started in the working directory, last used first. A listed model is the one the
 * conversation started with. */
MICROCODEX_API microcodex_conversations* microcodex_conversations_list(bool here, char** error);
/* The one with this ID, with the model it last used. Fails when there is none, or
 * it is damaged. */
MICROCODEX_API microcodex_conversations* microcodex_conversations_find(const char* id, char** error);
MICROCODEX_API void microcodex_conversations_free(microcodex_conversations* conversations);

typedef enum microcodex_saved_item_type {
    MICROCODEX_SAVED_MESSAGE = 0,
    /* text: the arguments, as JSON. */
    MICROCODEX_SAVED_TOOL_CALL = 1,
    /* text: the output. */
    MICROCODEX_SAVED_TOOL_OUTPUT = 2
} microcodex_saved_item_type;

/* Strings that do not apply are empty, never NULL. */
typedef struct microcodex_saved_item {
    microcodex_saved_item_type type;
    const char* text;
    /* Only for a message: "user", "assistant" or "developer". */
    const char* role;
    /* Only for a tool call. */
    const char* tool_name;
    /* Only for a tool call and its output. */
    const char* call_id;
} microcodex_saved_item;

typedef struct microcodex_saved_items {
    const microcodex_saved_item* items;
    size_t count;
} microcodex_saved_items;

/* What a saved conversation holds, oldest first. */
MICROCODEX_API microcodex_saved_items* microcodex_saved_items_read(const char* conversation_id, char** error);
MICROCODEX_API void microcodex_saved_items_free(microcodex_saved_items* items);

/* --- Events --------------------------------------------------------------- */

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
    /* text: a message for the user. */
    MICROCODEX_EVENT_NOTICE = 7,
    /* text: a message of the user that the model now has. An agent only reports
     * those of microcodex_agent_steer(). It has no turn_id when it starts the
     * next turn. */
    MICROCODEX_EVENT_USER_MESSAGE = 8,
    /* text: a message for the user from one of their command hooks. */
    MICROCODEX_EVENT_HOOK = 9,

    /* Only a session has the ones below. */

    /* text: the ID of the conversation that is now open. Its history follows, so
     * remove what you showed before. */
    MICROCODEX_EVENT_CONVERSATION = 10,
    /* text: a notice that only matters until the next one. */
    MICROCODEX_EVENT_PROGRESS = 11,
    /* text: a message for the user to edit and send. */
    MICROCODEX_EVENT_DRAFT = 12,
    /* text: what the user wants on the clipboard. */
    MICROCODEX_EVENT_COPY = 13,
    /* text: the pull request of the current branch and its state, or empty. */
    MICROCODEX_EVENT_PULL_REQUEST = 14,
    /* picker: a choice for the user. */
    MICROCODEX_EVENT_PICKER = 15,
    /* questions: what the turn that ended asked the user.
     * microcodex_session_answer() replies. */
    MICROCODEX_EVENT_QUESTIONS = 16,
    /* microcodex_session_busy() has changed. All events of a turn come between
     * two of these. */
    MICROCODEX_EVENT_BUSY_CHANGED = 17
} microcodex_event_type;

/* Lines that an edit changed, with the line before and after them. */
typedef struct microcodex_hunk {
    /* The numbers of the first changed line, before and after the edit. */
    size_t old_start;
    size_t new_start;
    /* Each starts with '-' when it was removed, '+' when it was added, and ' '
     * otherwise. */
    const char* const* lines;
    size_t line_count;
} microcodex_hunk;

typedef struct microcodex_edit {
    const char* path;
    const microcodex_hunk* hunks;
    size_t hunk_count;
} microcodex_edit;

typedef struct microcodex_option {
    const char* label;
    const char* description;
    /* Only in a picker: what microcodex_session_run_command() gets when the user
     * chooses it. */
    const char* command;
} microcodex_option;

typedef struct microcodex_picker {
    const char* title;
    const microcodex_option* options;
    size_t option_count;
    /* The option to start on. */
    size_t selected;
} microcodex_picker;

/* The user can also give an answer that is none of the options. */
typedef struct microcodex_question {
    const char* question;
    const char* header;
    const microcodex_option* options;
    size_t option_count;
    bool multi_select;
} microcodex_question;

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
    /* The length of `text`, which can hold null bytes of its own. */
    size_t text_length;
    /* These are NULL when they do not apply. `edit` is what a file edit that
     * succeeded has changed. */
    const microcodex_edit* edit;
    const microcodex_picker* picker;
    const microcodex_question* questions;
    size_t question_count;
} microcodex_event;

/* The event is valid until the callback returns. */
typedef void (*microcodex_event_callback)(void* context, const microcodex_event* event);

/* --- Images --------------------------------------------------------------- */

/* The text that attaches a PNG, JPEG, GIF or WebP file, to put anywhere in a
 * message for an agent or a session. `number` is what the message can call it:
 * 1 is "[Image #1]". The file is read when the message is sent. */
MICROCODEX_API char* microcodex_image(const char* path, unsigned number, char** error);

typedef struct microcodex_attached_image {
    const char* label; /* "[Image #1]" */
    const char* text;  /* what microcodex_image() returned */
} microcodex_attached_image;

/* The image is valid until the callback returns. */
typedef void (*microcodex_image_callback)(void* context, const microcodex_attached_image* image);
/* A message as a user should see it, with the label of each image in place of
 * its text. `on_image` can be NULL. It is called for each image, in order. */
MICROCODEX_API char* microcodex_shorten_images(const char* message, microcodex_image_callback on_image, void* context);

/* Saves the image on the system's clipboard in the temporary directory. Returns
 * its path, or NULL when there is none. */
MICROCODEX_API char* microcodex_clipboard_image(void);

/* --- Agent ---------------------------------------------------------------- */

/* Answers one message at a time, while your thread waits. For a user who works
 * with the agent, a session has more. */
typedef struct microcodex_agent microcodex_agent;

/* Asks the server for its models when `config` has none, so it can block for a
 * while. When only that fails, a notice says so, and the agent works with
 * built-in limits. `on_event` can be NULL. It is called by the thread in
 * microcodex_agent_new() or microcodex_agent_send(), one event at a time. */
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

/* --- Session -------------------------------------------------------------- */

/* An agent with all that microcodex offers a user, but its screen: turns that run
 * in the background, slash commands, pickers, questions, history and background
 * commands. Its functions are for one thread, except where they say otherwise. */
typedef struct microcodex_session microcodex_session;

/* Like microcodex_agent_new(). `on_event` is only called by your own thread, from
 * inside the functions below. `on_turn_event` gets the events of a turn, and
 * MICROCODEX_EVENT_PULL_REQUEST, from threads of the library, while your own
 * thread goes on. Neither can be NULL. */
MICROCODEX_API microcodex_session* microcodex_session_new(const microcodex_config* config,
                                                          microcodex_event_callback on_event,
                                                          microcodex_event_callback on_turn_event, void* context,
                                                          char** error);
/* Interrupts a running turn, waits for it, and stops the background commands. */
MICROCODEX_API void microcodex_session_free(microcodex_session* session);

/* Starts a conversation, or continues the one in the configuration, whose history
 * it reports as the events its turns had. Call it once, first. */
MICROCODEX_API bool microcodex_session_open(microcodex_session* session, char** error);
/* Finishes work that has ended. Call it over and over, for example ten times a
 * second. With `may_start`, a background command that ended can start a turn;
 * without, that waits, for example until the user has answered a question. */
MICROCODEX_API void microcodex_session_update(microcodex_session* session, bool may_start);

/* Starts a turn, or gives the running one another message. Returns false while
 * something else than a turn runs. */
MICROCODEX_API bool microcodex_session_send(microcodex_session* session, const char* message);
/* Runs a line such as "/effort high". What it does and its errors come as events.
 * Returns false when it does not name a command. */
MICROCODEX_API bool microcodex_session_run_command(microcodex_session* session, const char* line);
/* Sends one answer for each question last asked as the next message. */
MICROCODEX_API bool microcodex_session_answer(microcodex_session* session, const char* const* answers, size_t count,
                                              char** error);
/* Ends the running turn. A message it had not read then starts the next one. */
MICROCODEX_API void microcodex_session_interrupt(microcodex_session* session);

typedef enum microcodex_work {
    MICROCODEX_WORK_TURN = 0,
    /* /compact */
    MICROCODEX_WORK_COMPACTION = 1,
    /* Reading the saved conversations, for /resume. */
    MICROCODEX_WORK_LISTING = 2
} microcodex_work;

/* Whether anything runs. Callbacks can ask too. */
MICROCODEX_API bool microcodex_session_busy(const microcodex_session* session);
/* What runs, or ran last. */
MICROCODEX_API microcodex_work microcodex_session_work(const microcodex_session* session);
/* Whether the user has quit, with /quit. */
MICROCODEX_API bool microcodex_session_ended(const microcodex_session* session);

typedef struct microcodex_command {
    /* Without the '/'. */
    const char* name;
    const char* description;
    /* Such as "[level]", or empty when it takes no arguments. */
    const char* arguments;
    /* Whether it can also run while the session is busy. */
    bool during_turn;
} microcodex_command;

/* The slash commands, for a menu. They are valid as long as the session. */
MICROCODEX_API const microcodex_command* microcodex_session_commands(const microcodex_session* session, size_t* count);

typedef struct microcodex_status {
    const char* model;
    const char* reasoning_effort;
    bool fast_mode;
    /* The size of the context as of the last request, the size at which it is
     * full, how full it is in percent, and the window of the model. The last is
     * zero when the server does not say. */
    size_t context_tokens;
    size_t context_limit_tokens;
    size_t context_percent;
    size_t context_window_tokens;
    /* How many commands run in the background. */
    size_t background_commands;
} microcodex_status;

/* Callable from any thread, also during a turn. */
MICROCODEX_API microcodex_status* microcodex_session_status(microcodex_session* session);
MICROCODEX_API void microcodex_status_free(microcodex_status* status);

/* --- Dictation ------------------------------------------------------------ */

/* A recording from the microphone that becomes text. */
typedef struct microcodex_dictation microcodex_dictation;

/* Starts recording. It uses the login and the endpoint of `config`. */
MICROCODEX_API microcodex_dictation* microcodex_dictation_start(const microcodex_config* config);
/* Discards a recording that is not finished. */
MICROCODEX_API void microcodex_dictation_free(microcodex_dictation* dictation);
/* False once the recording has ended, which it also does on its own when it gets
 * too long. */
MICROCODEX_API bool microcodex_dictation_recording(const microcodex_dictation* dictation);
/* Ends the recording and starts to turn it into text. */
MICROCODEX_API void microcodex_dictation_finish(microcodex_dictation* dictation);
/* Whether microcodex_dictation_text() has a result. Call it over and over. */
MICROCODEX_API bool microcodex_dictation_done(microcodex_dictation* dictation);
/* What was said, which is empty when nothing was heard. Call it once, when done. */
MICROCODEX_API char* microcodex_dictation_text(microcodex_dictation* dictation, char** error);

#ifdef __cplusplus
}
#endif

/* NOLINTEND */

#endif
