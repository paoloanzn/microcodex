// SPDX-License-Identifier: Apache-2.0
import Foundation

struct Request: Encodable, Sendable {
    enum Operation: String, Encodable { case send, command, answer, interrupt }
    let op: Operation
    var text: String?
    var answers: [String]?
    var images: [String]?
}

struct Command: Decodable, Sendable, Identifiable {
    let name: String
    let description: String
    let arguments: String?
    let duringTurn: Bool
    var id: String { name }
    var line: String { "/" + name }
}

struct Status: Decodable, Sendable {
    let busy: Bool
    let model: String
    let effort: String
    let contextPercent: Int
    let backgroundCommands: Int
    // Earlier serve versions only report the integer percentage.
    var contextTokens: Int?
    var contextLimitTokens: Int?
    var contextWindowTokens: Int?

    var contextFraction: Double {
        if let used = contextTokens, let limit = contextLimitTokens, limit > 0 {
            return min(1, max(0, Double(used) / Double(limit)))
        }
        return min(1, max(0, Double(contextPercent) / 100))
    }

    var contextSummary: String {
        var text = "\(contextPercent)% used"
        if let used = contextTokens, let limit = contextLimitTokens, limit > 0 {
            text += " · ≈\(used.formatted()) of \(limit.formatted()) usable tokens"
        }
        if let window = contextWindowTokens, window > 0 {
            text += " · \(window.formatted())-token window"
        }
        return text
    }
}

struct Choices: Decodable, Sendable, Identifiable {
    struct Option: Decodable, Sendable {
        let label: String
        let description: String?
        let command: String
    }
    var id: String { title }
    let title: String
    let selected: Int
    let options: [Option]

    var initialSelection: Int {
        // Return should never restore files unless the user moved to that option.
        if title == "Files", let chat = options.firstIndex(where: { $0.command.hasSuffix(" chat") }) {
            return chat
        }
        return options.indices.contains(selected) ? selected : 0
    }
}

struct Question: Decodable, Sendable {
    struct Option: Decodable, Sendable {
        let label: String
        let description: String?
    }
    let question: String
    let header: String?
    let multiSelect: Bool
    let options: [Option]
}

struct Edit: Decodable, Sendable {
    struct Hunk: Decodable, Sendable {
        let oldStart: Int
        let newStart: Int
        let lines: [String]
    }
    let path: String
    let hunks: [Hunk]
}

// serve omits empty strings and, during replay, the name of a finished tool.
enum Event: Decodable, Sendable {
    case commands([Command]), conversation(String), status(Status)
    case user(String), started, delta(String), completed, interrupted(String)
    case tool(String, String, String), result(String, String, Bool, Edit?)
    case notice(String), hook(String), error(String), draft(String), copy(String), pullRequest(String)
    case picker(Choices), questions([Question]), unknown

    private enum Key: CodingKey {
        case event, commands, id, text, reason, call, tool, args, output, ok, edit, message, questions
    }

    init(from decoder: Decoder) throws {
        let data = try decoder.container(keyedBy: Key.self)
        func string(_ key: Key) throws -> String { try data.decodeIfPresent(String.self, forKey: key) ?? "" }
        switch try data.decode(String.self, forKey: .event) {
        case "commands": self = .commands(try data.decode([Command].self, forKey: .commands))
        case "conversation": self = .conversation(try string(.id))
        case "status": self = .status(try Status(from: decoder))
        case "user_message": self = .user(try string(.text))
        case "turn_started": self = .started
        case "text_delta": self = .delta(try string(.text))
        case "turn_completed": self = .completed // text repeats the streamed answer
        case "turn_interrupted": self = .interrupted(try string(.reason))
        case "tool_started": self = try .tool(string(.call), string(.tool), string(.args))
        case "tool_finished":
            self = try .result(string(.call), string(.output), data.decode(Bool.self, forKey: .ok),
                               data.decodeIfPresent(Edit.self, forKey: .edit))
        case "notice": self = .notice(try string(.message))
        case "hook": self = .hook(try string(.message))
        case "error": self = .error(try string(.message))
        case "draft": self = .draft(try string(.text))
        case "copy": self = .copy(try string(.text))
        case "pull_request": self = .pullRequest(try string(.text))
        case "picker": self = .picker(try Choices(from: decoder))
        case "questions": self = .questions(try data.decode([Question].self, forKey: .questions))
        default: self = .unknown
        }
    }
}

// Split bytes, not Strings: a pipe read can end halfway through a UTF-8 scalar.
struct EventReader {
    private var partial = Data()
    private let decoder: JSONDecoder = {
        let decoder = JSONDecoder()
        decoder.keyDecodingStrategy = .convertFromSnakeCase
        return decoder
    }()

    mutating func read(_ bytes: Data) -> [Event] {
        var events: [Event] = []
        var rest = bytes[...]
        while let end = rest.firstIndex(of: 10) {
            partial.append(rest[..<end])
            if !partial.isEmpty {
                do { events.append(try decoder.decode(Event.self, from: partial)) }
                catch { events.append(.error("Could not read a MicroCodex event: \(error)")) }
                partial.removeAll(keepingCapacity: true)
            }
            rest = rest[rest.index(after: end)...]
        }
        partial.append(rest)
        return events
    }
}

@MainActor
final class Server {
    private let process = Process()
    private let input = Pipe()
    private let writes = DispatchQueue(label: "microcodex.stdin")
    private let receive: @MainActor @Sendable ([Event]) -> Void

    static let path = (ProcessInfo.processInfo.environment["PATH"] ?? "")
        + ":\(NSHomeDirectory())/.local/bin:/opt/homebrew/bin:/usr/local/bin"

    static var executable: String? {
        if let override = ProcessInfo.processInfo.environment["MICROCODEX_BIN"] { return override }
        if let chosen = UserDefaults.standard.string(forKey: "executable") { return chosen }
        return path.split(separator: ":").filter { $0.hasPrefix("/") }.map { $0 + "/microcodex" }
            .first(where: FileManager.default.isExecutableFile(atPath:))
    }

    init(executable: String, folder: URL, resume: String? = nil,
         environment: [String: String] = ProcessInfo.processInfo.environment,
         receive: @escaping @MainActor @Sendable ([Event]) -> Void,
         exited: @escaping @MainActor @Sendable (Int32) -> Void) throws {
        self.receive = receive
        let output = Pipe(), errors = Pipe()
        process.executableURL = URL(fileURLWithPath: executable)
        process.currentDirectoryURL = folder
        process.arguments = ["serve"] + (resume.map { ["resume", $0] } ?? [])
        process.environment = environment.merging(["PATH": Self.path, "MICROCODEX_NO_UPDATE_CHECK": "1"]) { _, new in new }
        process.standardInput = input
        process.standardOutput = output
        process.standardError = errors
        _ = fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1)
        try process.run()

        // Drain both streams independently. Deliver exit only after all queued events.
        let group = DispatchGroup()
        DispatchQueue.global(qos: .userInitiated).async(group: group) {
            var reader = EventReader()
            while true {
                let chunk = output.fileHandleForReading.availableData
                if chunk.isEmpty { break }
                let batch = reader.read(chunk)
                if !batch.isEmpty { DispatchQueue.main.async { receive(batch) } }
            }
        }
        DispatchQueue.global().async(group: group) {
            while true {
                let chunk = errors.fileHandleForReading.availableData
                if chunk.isEmpty { break }
                let text = String(decoding: chunk, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
                DispatchQueue.main.async { receive([.error(text)]) }
            }
        }
        DispatchQueue.global().async(group: group) { [process] in process.waitUntilExit() }
        group.notify(queue: .main) { [process] in exited(process.terminationStatus) }
    }

    func send(_ request: Request) {
        writes.async { [input, receive] in
            do {
                var line = try JSONEncoder().encode(request)
                line.append(10)
                try input.fileHandleForWriting.write(contentsOf: line)
            } catch {
                DispatchQueue.main.async { receive([.error("Could not send: \(error.localizedDescription)")]) }
            }
        }
    }

    func close() {
        writes.async { [input] in try? input.fileHandleForWriting.close() }
        if process.isRunning { process.terminate() }
    }
}
