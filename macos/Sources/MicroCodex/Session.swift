// SPDX-License-Identifier: Apache-2.0
import AppKit
import Observation

// Only bash uses these envelopes. A file read or agent response can itself
// contain JSON with an exit_code; it must remain intact for inspection.
enum ShellResult {
    case exited(Int, stdout: String, stderr: String)
    case started(pid: Int, outputFile: String)

    init?(_ output: String) {
        guard let fields = try? JSONSerialization.jsonObject(with: Data(output.utf8)) as? [String: Any] else { return nil }
        if let code = fields["exit_code"] as? Int, let out = fields["stdout"] as? String, let err = fields["stderr"] as? String {
            self = .exited(code, stdout: out, stderr: err)
        } else if let pid = fields["pid"] as? Int, let path = fields["output_file"] as? String {
            self = .started(pid: pid, outputFile: path)
        } else { return nil }
    }
}

@MainActor @Observable
final class Entry: Identifiable {
    enum Kind { case user, assistant, tool, notice, hook, error }
    let id = UUID()
    let kind: Kind
    var text: String
    let tool: String
    var output = ""
    var ok: Bool?
    var shell: ShellResult?
    var stopped = false
    var edit: Edit?
    var streaming = false
    // The text with "[Image #1]" in place of the tag that stands for an image.
    var shown: String {
        text.replacing(#/<image name=(\[Image #\d+\]) path="[^\n]*?"></image>/#) { $0.output.1 }
    }

    init(_ kind: Kind, _ text: String, tool: String = "") {
        self.kind = kind
        self.text = text
        self.tool = tool
    }
}

@MainActor @Observable
final class Session {
    private var server: Server?
    private var generation = 0
    private var tools: [String: Entry] = [:]
    private var response: Entry?
    private var listing = false
    private var drafts: [String: String] = [:]
    private(set) var folder: URL?
    private(set) var recent: [String]
    private let defaults: UserDefaults
    private(set) var status: Status?
    private(set) var commands: [Command] = []
    private(set) var history: [Choices.Option] = []
    private var chatIndex = 0
    private(set) var conversation = ""
    var currentChat: String { "/resume " + conversation }
    // The server omits the open conversation. Keep its row under the pointer
    // when switching chats, including while the new history is loading.
    var chats: [Choices.Option] {
        var rows = history.filter { $0.command != currentChat }
        let current = Choices.Option(label: "Current", description: title.isEmpty ? "New Chat" : title, command: currentChat)
        rows.insert(current, at: min(chatIndex, rows.count))
        return rows
    }
    private(set) var title = ""
    private(set) var entries: [Entry] = []
    private(set) var pullRequest = ""
    private(set) var runningTurn = false
    private(set) var failure: String?
    private(set) var questions: [Question] = []
    var picker: Choices?
    var draft = "" {
        didSet { if draft != oldValue { picker = nil } }
    }
    // Files that go with the next message.
    var images: [URL] = []
    var focusRequest = 0
    var questionsVisible = false
    var ready: Bool { status != nil && failure == nil }
    var busy: Bool { status?.busy == true || listing }
    var canSwitch: Bool { !busy && (status?.backgroundCommands ?? 0) == 0 }
    var canChat: Bool { ready && (!busy || runningTurn) }

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
        recent = defaults.stringArray(forKey: "folders") ?? []
    }

    func start(folder: URL, resume: String? = nil, executable: String? = Server.executable,
               environment: [String: String] = ProcessInfo.processInfo.environment) {
        stop()
        if self.folder != folder { drafts.removeAll() }
        else if !draft.isEmpty && !conversation.isEmpty { drafts[conversation] = draft }
        self.folder = folder
        recent = [folder.path] + recent.filter { $0 != folder.path }.prefix(7)
        defaults.set(recent, forKey: "folders")
        commands = []
        pullRequest = ""
        history = []
        chatIndex = 0
        failure = nil
        reset(to: "")
        guard let executable else {
            failure = "Choose the microcodex executable, or install the CLI and run microcodex login in Terminal."
            return
        }
        do {
            server = try Server(executable: executable, folder: folder, resume: resume, environment: environment) { [weak self, generation] events in
                guard let self, self.generation == generation else { return }
                for event in events where self.generation == generation { apply(event) }
            } exited: { [weak self, generation] code in
                guard let self, self.generation == generation else { return }
                disconnect()
                failure = code == 0 ? "Session closed" : "MicroCodex exited with status \(code)"
            }
        } catch { failure = error.localizedDescription }
    }

    func stop() {
        generation += 1
        server?.close()
        disconnect()
        if folder != nil { failure = "Session closed" }
    }

    private func disconnect() {
        server = nil
        status = nil
        picker = nil
        questionsVisible = false
        listing = false
        finishTurn()
    }

    private func reset(to id: String) {
        finishTurn()
        entries.removeAll()
        questions = []
        questionsVisible = false
        picker = nil
        title = ""
        conversation = id
        draft = drafts.removeValue(forKey: id) ?? ""
        focusRequest += 1
    }

    private func finishTurn() {
        runningTurn = false
        response?.streaming = false
        response = nil
        for entry in tools.values { entry.ok = false; entry.stopped = true }
        tools.removeAll()
    }

    func command(for text: String) -> Command? {
        guard text.first == "/" else { return nil }
        let token = text.prefix { !$0.isWhitespace }
        return commands.first { $0.line == token }
    }

    func available(_ command: Command) -> Bool { ready && (!busy || command.duringTurn) }

    func run(_ text: String) {
        guard let command = command(for: text), available(command) else { return }
        // Dismiss before dispatch: /fork and /rewind may immediately return another list.
        picker = nil
        server?.send(Request(op: .command, text: text))
    }

    func submit() {
        guard !draft.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return }
        if let command = command(for: draft) {
            guard available(command) else { return }
            run(draft)
        } else {
            guard canChat else { return }
            server?.send(Request(op: .send, text: draft, images: images.isEmpty ? nil : images.map(\.path)))
            images = []
        }
        draft = ""
    }

    func answer(_ answers: [String]) {
        guard canChat, answers.count == questions.count else { return }
        server?.send(Request(op: .answer, answers: answers))
        questions = []
        questionsVisible = false
    }

    func interrupt() { server?.send(Request(op: .interrupt)) }

    func refresh() {
        guard !busy, ready, server != nil, command(for: "/resume") != nil else { return }
        // A bare /resume is asynchronous and returns a picker excluding this chat.
        listing = true
        server?.send(Request(op: .command, text: "/resume"))
    }

    func apply(_ event: Event) {
        switch event {
        case .commands(let list): commands = list
        case .conversation(let id):
            if server != nil && commands.isEmpty {
                stop()
                failure = "This executable uses an older serve protocol. Choose a newer build of microcodex."
                return
            }
            if !draft.isEmpty && !conversation.isEmpty { drafts[conversation] = draft }
            if id != conversation {
                let rows = chats
                chatIndex = rows.firstIndex { $0.command == "/resume " + id } ?? 0
                if !title.isEmpty { history = rows.filter { $0.command != "/resume " + id } }
            }
            reset(to: id)
            refresh()
        case .status(let value):
            let first = status == nil
            status = value
            if !value.busy && runningTurn { finishTurn() }
            if first { refresh() }
        case .user(let text):
            questions = []
            questionsVisible = false
            let entry = Entry(.user, text)
            if title.isEmpty { title = String(entry.shown.prefix(90)).components(separatedBy: .newlines)[0] }
            entries.append(entry)
        case .started: runningTurn = true
        case .delta(let text):
            if let response, entries.last === response {
                response.text += text
            } else {
                response?.streaming = false
                let entry = Entry(.assistant, text)
                entry.streaming = runningTurn
                entries.append(entry)
                response = entry
            }
        case .completed: finishTurn()
        case .interrupted(let reason):
            finishTurn()
            entries.append(Entry(.notice, reason.isEmpty ? "Interrupted" : reason))
        case .tool(let call, let name, let args):
            let entry = Entry(.tool, args, tool: name)
            tools[call] = entry
            entries.append(entry)
        case .result(let call, let output, let ok, let edit):
            let pending = tools.removeValue(forKey: call)
            let entry = pending ?? Entry(.tool, "", tool: "Tool")
            if pending == nil { entries.append(entry) }
            entry.output = output
            entry.ok = ok
            if entry.tool == "bash" {
                entry.shell = ShellResult(output)
                // The tool itself can succeed even when the command exits nonzero.
                if case .exited(let code, _, _) = entry.shell, code != 0 { entry.ok = false }
                entry.stopped = output.hasSuffix(" interrupted")
            }
            entry.edit = edit
        case .notice(let text):
            if text != "Conversation reset" || !entries.isEmpty { entries.append(Entry(.notice, text)) }
        case .hook(let text): entries.append(Entry(.hook, text))
        case .error(let message):
            if listing {
                listing = false
                if message == "There is no earlier conversation in this directory" {
                    history = []
                    return
                }
            }
            entries.append(Entry(.error, message))
        case .draft(let text): draft = text; focusRequest += 1
        case .copy(let text):
            copyText(text)
            entries.append(Entry(.notice, "Copied to clipboard"))
        case .pullRequest(let text): pullRequest = text
        case .picker(let choices):
            if choices.title == "Resume" {
                history = choices.options
                if listing { listing = false; return }
            }
            picker = choices
            focusRequest += 1
        case .questions(let list): questions = list; questionsVisible = !list.isEmpty
        case .unknown: break
        }
    }
}

@MainActor
func copyText(_ text: String) {
    NSPasteboard.general.clearContents()
    NSPasteboard.general.setString(text, forType: .string)
}
