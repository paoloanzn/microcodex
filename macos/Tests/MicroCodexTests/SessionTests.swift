// SPDX-License-Identifier: Apache-2.0
import Foundation
import Testing
@testable import MicroCodex

@MainActor
struct SessionTests {
    private func replay(_ lines: String) -> Session {
        var reader = EventReader()
        let session = Session()
        for byte in (lines + "\n").utf8 {
            for event in reader.read(Data([byte])) { session.apply(event) }
        }
        return session
    }

    @Test func streamAndReplay() {
        let session = replay(#"""
        {"event":"conversation","id":"first"}
        {"event":"user_message","text":"Hello"}
        {"event":"turn_started"}
        {"event":"text_delta","text":"Café"}
        {"event":"text_delta","text":" ☕"}
        {"event":"turn_completed","text":"Café ☕"}
        """#)
        #expect(session.entries.count == 2)
        #expect(session.entries.last?.text == "Café ☕")
        #expect(!session.runningTurn)
        session.apply(.conversation("second"))
        session.apply(.delta("Saved"))
        session.apply(.completed)
        #expect(session.entries.count == 1)
        #expect(session.entries.last?.streaming == false)
    }

    @Test func sidebarKeepsSelectionInPlaceDuringReplay() {
        let session = Session()
        session.apply(.conversation("a"))
        session.apply(.user("First"))
        let first = Choices.Option(label: "A", description: "First", command: "/resume a")
        let second = Choices.Option(label: "B", description: "Second", command: "/resume b")
        let third = Choices.Option(label: "C", description: "Third", command: "/resume c")
        session.apply(.picker(Choices(title: "Resume", selected: 0, options: [second, third])))
        let original = session.chats.map(\.command)
        session.apply(.conversation("c"))
        #expect(session.chats.map(\.command) == original)
        session.apply(.user("Third"))
        session.apply(.picker(Choices(title: "Resume", selected: 0, options: [first, second])))
        #expect(session.chats.map(\.command) == original)
        #expect(session.chats[2].command == session.currentChat)
        #expect(session.chats[2].description == "Third")
        session.apply(.conversation("new"))
        #expect(session.chats.first?.command == "/resume new")
    }

    @Test func imagesOfAMessageAreShownAsLabels() {
        let session = Session()
        let text = #"<image name=[Image #1] path="/tmp/a.png"></image> Compare"#
        session.apply(.user(text))
        #expect(session.title == "[Image #1] Compare")
        #expect(session.entries.last?.shown == "[Image #1] Compare")
        #expect(session.entries.last?.text == text)
    }

    @Test func toolResultsCanArriveOutOfOrder() {
        let session = replay(#"""
        {"event":"tool_started","call":"a","tool":"read"}
        {"event":"tool_started","call":"b","tool":"edit"}
        {"event":"tool_finished","call":"b","ok":true,"edit":{"path":"file","hunks":[{"old_start":1,"new_start":2,"lines":["-a","+b"]}]}}
        {"event":"tool_finished","call":"a","ok":false,"output":"Error"}
        """#)
        #expect(session.entries.first?.output == "Error")
        #expect(session.entries.last?.edit?.hunks.first?.newStart == 2)
        #expect(session.entries.last?.ok == true)
    }

    @Test func capacityUsesUsableLimitAndSupportsOlderServers() throws {
        let session = replay(#"""
        {"event":"status","busy":false,"model":"test","effort":"high","context_percent":18,"background_commands":0}
        """#)
        let legacy = try #require(session.status)
        #expect(legacy.contextWindowTokens == nil)
        #expect(legacy.contextFraction == 0.18)
        var usage = legacy
        usage.contextWindowTokens = 272000
        usage.contextLimitTokens = 258400
        usage.contextTokens = 129200
        #expect(usage.contextFraction == 0.5)
        usage.contextTokens = 275000
        #expect(usage.contextFraction == 1)
    }

    @Test func shellExitAndBackgroundLaunch() throws {
        let session = replay(#"""
        {"event":"tool_started","call":"a","tool":"bash","args":"{\"command\":\"make\"}"}
        {"event":"tool_finished","call":"a","ok":true,"output":"{\"stdout\":\"start\\n\",\"stderr\":\"failed\",\"exit_code\":2}"}
        {"event":"tool_started","call":"b","tool":"bash"}
        {"event":"tool_finished","call":"b","ok":true,"output":"{\"pid\":44,\"output_file\":\"log\"}"}
        {"event":"tool_started","call":"c","tool":"read"}
        {"event":"tool_finished","call":"c","ok":true,"output":"{\"exit_code\":4,\"stdout\":\"text\",\"stderr\":\"\"}"}
        {"event":"tool_started","call":"d","tool":"bash"}
        {"event":"turn_interrupted","reason":"Stopped"}
        """#)
        let entries = session.entries
        try #require(entries.count >= 4)
        #expect(entries[0].ok == false)
        guard case .exited(2, "start\n", "failed") = entries[0].shell else {
            Issue.record("Shell streams must stay separate")
            return
        }
        guard case .started(44, "log") = entries[1].shell else {
            Issue.record("Background launch has no exit code")
            return
        }
        #expect(entries[2].shell == nil)
        #expect(entries[2].ok == true)
        #expect(entries[3].stopped)
    }

    @Test func commandsAndSteering() throws {
        let session = replay(#"""
        {"event":"commands","commands":[{"name":"new","description":"New","during_turn":false},{"name":"ps","description":"Stop","during_turn":true}]}
        {"event":"status","busy":true,"model":"test","effort":"medium","context_percent":12,"background_commands":1}
        {"event":"turn_started"}
        """#)
        let ps = try #require(session.command(for: "/ps stop 24"))
        let new = try #require(session.command(for: "/new"))
        #expect(session.available(ps))
        #expect(!session.available(new))
        #expect(session.command(for: "/etc/hosts") == nil)
        #expect(session.canChat)
        session.apply(.interrupted("Stopped"))
        #expect(!session.canChat)
        #expect(session.entries.last?.text == "Stopped")
    }

    @Test func inlineChoicesPreserveDraft() throws {
        let session = replay(#"""
        {"event":"commands","commands":[{"name":"model","description":"Model","during_turn":false}]}
        {"event":"status","busy":false,"model":"b","effort":"medium","context_percent":0,"background_commands":0}
        {"event":"draft","text":"Unsent"}
        {"event":"picker","title":"Model","selected":1,"options":[{"label":"a","command":"/model a"},{"label":"b","command":"/model b"}]}
        """#)
        let models = try #require(session.picker)
        #expect(models.initialSelection == 1)
        session.run(models.options[0].command)
        #expect(session.picker == nil)
        #expect(session.draft == "Unsent")
        session.apply(.picker(models))
        session.draft += " message"
        #expect(session.picker == nil)
        #expect(session.draft == "Unsent message")
    }

    @Test func restoreRequiresExplicitFileSelection() throws {
        let session = replay(#"""
        {"event":"picker","title":"Files","selected":0,"options":[{"label":"Chat and files","command":"/rewind 2 files"},{"label":"Chat only","command":"/rewind 2 chat"}]}
        """#)
        let files = try #require(session.picker)
        #expect(files.options[files.initialSelection].command == "/rewind 2 chat")
    }

    @Test func questionOrderAndCustomInput() throws {
        let session = replay(#"""
        {"event":"questions","questions":[{"question":"Which?","multi_select":true,"options":[{"label":"Swift"},{"label":"C++"}]},{"question":"When?","multi_select":false,"options":[{"label":"Today"}]}]}
        """#)
        let first = try #require(session.questions.first)
        let last = try #require(session.questions.last)
        #expect(Answer(selected: [1, 0], other: "Ruby").text(for: first) == "Swift, C++, Ruby")
        #expect(Answer(selected: [0], other: "Tomorrow").text(for: last) == "Tomorrow")
    }

    @Test func malformedLineDoesNotLoseNextEvent() {
        var reader = EventReader()
        let events = reader.read(Data("oops\n{\"event\":\"draft\",\"text\":\"edit me\"}\n".utf8))
        let session = Session()
        events.forEach { session.apply($0) }
        #expect(session.entries.first?.kind == .error)
        #expect(session.draft == "edit me")
    }
}

// Exercise the real child process and the repository's existing HTTP fixture.
// This stays opt-in so the Swift package also builds and tests independently.
@MainActor
@Test(.enabled(if: ProcessInfo.processInfo.environment["MICROCODEX_INTEGRATION"] == "1"),
      arguments: ["tool-edit", "interrupt-output"])
func serveRoundTrip(scenario: String) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().appendingPathComponent("../../..")
        .standardizedFileURL
    let temp = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let folder = temp.appendingPathComponent("project")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: temp) }
    let credentials = #"{"auth_mode":"chatgpt","tokens":{"id_token":"test-id-token","access_token":"test-access-token","refresh_token":"test-refresh-token","account_id":"test-account"}}"#
    try credentials.write(to: temp.appendingPathComponent("auth.json"), atomically: true, encoding: .utf8)
    let target = folder.appendingPathComponent("edit-target.txt")
    try "line one\nline two\nline three\n".write(to: target, atomically: true, encoding: .utf8)
    let portFile = temp.appendingPathComponent("port")
    let mock = Process()
    mock.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    // The Ruby shipped with macOS predates Enumerable.filter_map.
    mock.arguments = ["ruby", "-e", "module Enumerable; def filter_map(&b); map(&b).compact; end unless method_defined?(:filter_map); end; load ARGV.shift",
                      root.appendingPathComponent("tests/mock-server.rb").path, scenario, portFile.path, temp.path]
    try mock.run()
    defer { if mock.isRunning { mock.terminate() } }
    func untilReady(_ condition: () -> Bool) async throws {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition() {
            try #require(ContinuousClock.now < deadline, "Timed out waiting for the server")
            try await Task.sleep(for: .milliseconds(20))
        }
    }
    try await untilReady { FileManager.default.fileExists(atPath: portFile.path) }
    let port = try #require(String(contentsOf: portFile, encoding: .utf8).split(separator: "\n").first)
    let suite = UUID().uuidString
    let defaults = try #require(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    let session = Session(defaults: defaults)
    session.start(folder: folder, executable: root.appendingPathComponent("build/microcodex").path,
                  environment: ["CODEX_HOME": temp.path, "MICROCODEX_API_ENDPOINT": "http://127.0.0.1:\(port)/responses"])
    defer { session.stop() }
    try await untilReady { (session.ready && !session.busy) || session.failure != nil }
    try #require(session.ready)
    if scenario == "interrupt-output" {
        session.draft = "Start interrupt test"
        session.submit()
        try await untilReady { session.entries.last?.text == "Partial answer" }
        #expect(session.runningTurn)
        session.draft = "continue"
        session.submit()
        session.interrupt()
        try await untilReady { !session.busy && session.entries.last?.text == "Continued partial answer" }
        #expect(session.entries.contains { $0.text == "Codex turn was interrupted" })
    } else {
        let id = session.conversation
        #expect(session.status?.contextWindowTokens == 272000)
        #expect(session.status?.contextLimitTokens == 258400)
        session.run("/context 100000")
        try await untilReady { session.status?.contextWindowTokens == 100000 }
        #expect(session.status?.contextLimitTokens == 95000)
        session.draft = "Edit the requested file"
        session.submit()
        try await untilReady { !session.busy && session.entries.contains { $0.kind == .assistant || $0.kind == .error } }
        #expect(session.entries.contains { $0.edit?.path == "edit-target.txt" })
        #expect(try String(contentsOf: target, encoding: .utf8).contains("line two changed"))
        session.draft = "Follow-up"
        session.run("/new")
        try await untilReady { !session.busy && !session.history.isEmpty }
        let command = try #require(session.history.first?.command)
        #expect(command == "/resume " + id)
        #expect(session.picker == nil)
        session.run(command)
        try await untilReady { !session.busy && session.conversation == id && session.entries.contains { $0.kind == .assistant } }
        #expect(session.entries.contains { $0.text == "Edited edit-target.txt" })
        #expect(session.draft == "Follow-up")
        session.run("/fork")
        try await untilReady { session.picker != nil }
        let fork = try #require(session.picker?.options.first?.command)
        session.run(fork)
        #expect(session.picker == nil)
        try await untilReady { session.picker != nil || session.conversation != id }
        if let files = session.picker {
            #expect(files.title == "Files")
            let chatOnly = files.options[files.initialSelection]
            try #require(chatOnly.command.hasSuffix(" chat"))
            session.run(chatOnly.command)
        }
        try await untilReady { !session.busy && session.conversation != id && session.draft == "Edit the requested file" }
        #expect(try String(contentsOf: target, encoding: .utf8).contains("line two changed"))
    }
    session.run("/quit")
    try await untilReady { session.failure != nil }
    #expect(session.failure == "Session closed")
}
