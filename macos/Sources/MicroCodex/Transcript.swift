// SPDX-License-Identifier: Apache-2.0
import SwiftUI

struct Transcript: View {
    let session: Session
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ViewState private var following = true
    @ViewState private var awayFromBottom = false
    @ViewState private var position = ScrollPosition(edge: .bottom)

    var body: some View {
        ScrollView {
            LazyVStack(alignment: .leading, spacing: 22) {
                ForEach(session.entries) { entry in
                    Message(entry: entry)
                }
                if session.runningTurn, let last = session.entries.last,
                   !last.streaming && !(last.kind == .tool && last.ok == nil) {
                    Label("Thinking", systemImage: "ellipsis.bubble")
                        .symbolEffect(.pulse, options: .repeating, isActive: !reduceMotion)
                        .font(.callout).foregroundStyle(.secondary)
                        .transition(.opacity)
                }
            }.padding(.vertical, 24).frame(maxWidth: 744).padding(.horizontal, 20)
                .frame(maxWidth: .infinity)
        }.scrollPosition($position)
            .defaultScrollAnchor(.bottom, for: .initialOffset)
            // Let the scroll view anchor growth, including composer resizing.
            // Never issue a scroll request on each line of a streamed response.
            .defaultScrollAnchor(following ? .bottom : nil, for: .sizeChanges)
            .onScrollGeometryChange(for: Bool.self) { geometry in
                geometry.visibleRect.maxY < geometry.contentSize.height - 32
            } action: { _, away in
                awayFromBottom = away
            }
            .onScrollPhaseChange { _, phase, context in
                if phase == .idle {
                    let geometry = context.geometry
                    following = geometry.visibleRect.maxY >= geometry.contentSize.height - 32
                } else if phase == .interacting { following = false }
            }
            .onChange(of: session.entries.last?.id) { if session.entries.last?.kind == .user { follow() } }
            .overlay(alignment: .bottom) {
                if awayFromBottom && !following {
                    Button("Latest", systemImage: "arrow.down") {
                        withAnimation(reduceMotion ? nil : .smooth(duration: 0.26)) { follow() }
                    }.labelStyle(.iconOnly).buttonStyle(.plain).frame(width: 34, height: 34)
                        .floatingSurface(radius: 17).padding(.bottom, 8)
                        .transition(reduceMotion ? .identity : .opacity.combined(with: .scale(scale: 0.92)))
                }
            }.animation(reduceMotion ? nil : .smooth(duration: 0.16), value: awayFromBottom && !following)
    }

    private func follow() { following = true; position.scrollTo(edge: .bottom) }
}

private struct Message: View {
    let entry: Entry
    var body: some View {
        switch entry.kind {
        case .user:
            Text(entry.shown).font(.system(size: 15)).lineSpacing(3).textSelection(.enabled)
                .padding(.horizontal, 17).padding(.vertical, 12)
                .background(.primary.opacity(0.06), in: .rect(cornerRadius: 18))
                .frame(maxWidth: 580, alignment: .trailing).frame(maxWidth: .infinity, alignment: .trailing)
                .contextMenu { Button("Copy") { copyText(entry.text) } }
        case .assistant:
            VStack(alignment: .leading, spacing: 10) {
                if entry.streaming {
                    Text(entry.text).textSelection(.enabled).lineSpacing(4)
                } else {
                    Markdown(text: entry.text)
                    CopyButton(text: entry.text).font(.callout)
                }
            }.font(.system(size: 15))
        case .tool: ToolCall(entry: entry)
        case .notice, .hook, .error:
            HStack(alignment: .top, spacing: 8) {
                Image(systemName: entry.kind == .error ? "exclamationmark.triangle" : entry.kind == .hook ? "link" : "info.circle")
                Text(entry.text).textSelection(.enabled).lineSpacing(2)
            }.foregroundStyle(entry.kind == .error ? Color.red : Color.secondary).font(.callout)
        }
    }
}

private struct CopyButton: View {
    let text: String
    @ViewState private var copied = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
        Button("Copy", systemImage: copied ? "checkmark" : "doc.on.doc") {
            copyText(text)
            copied = true
        }.labelStyle(.iconOnly).buttonStyle(.borderless).foregroundStyle(.secondary).help(copied ? "Copied" : "Copy")
            .contentTransition(reduceMotion ? .identity : .symbolEffect(.replace))
            .animation(reduceMotion ? nil : .smooth(duration: 0.18), value: copied)
            .task(id: copied) {
                if copied { try? await Task.sleep(for: .seconds(1.5)); copied = false }
            }
    }
}

private struct CodeBlock: View {
    let title: String
    let text: String
    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text(title).font(.callout.weight(.medium)).foregroundStyle(.secondary)
                Spacer()
                CopyButton(text: text)
            }
            ScrollView(.horizontal) {
                Text(verbatim: text).font(.system(size: 13, design: .monospaced)).textSelection(.enabled)
                    .lineSpacing(3).fixedSize()
            }
        }.padding(14).background(.primary.opacity(0.045), in: .rect(cornerRadius: 12))
    }
}

// Only parse a response when the stream settles. Inline formatting stays native
// (including links and selection); code keeps its exact whitespace and a copy action.
private struct Markdown: View {
    enum Block { case prose(String), heading(String), code(String, String) }
    let blocks: [Block]
    init(text: String) {
        var result: [Block] = [], buffer: [String] = []
        var language: String?
        func flush() {
            guard !buffer.isEmpty else { return }
            let value = buffer.joined(separator: "\n")
            if let language { result.append(.code(language.isEmpty ? "Code" : language, value)) }
            else { result.append(.prose(value)) }
            buffer.removeAll()
        }
        for line in text.components(separatedBy: "\n") {
            if line.hasPrefix("```") {
                flush()
                language = language == nil ? String(line.dropFirst(3)) : nil
            } else if language != nil { buffer.append(line) }
            else if line.isEmpty { flush() }
            else if line.hasPrefix("#"), line.drop(while: { $0 == "#" }).first == " " {
                flush()
                result.append(.heading(String(line.drop(while: { $0 == "#" }).dropFirst())))
            } else if line.hasPrefix("- ") || line.hasPrefix("* ") { buffer.append("• " + line.dropFirst(2)) }
            else { buffer.append(line) }
        }
        flush()
        blocks = result
    }

    private func formatted(_ text: String) -> Text {
        let parsed = try? AttributedString(markdown: text, options: .init(interpretedSyntax: .inlineOnlyPreservingWhitespace))
        return Text(parsed ?? AttributedString(text))
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            ForEach(blocks.indices, id: \.self) { i in
                switch blocks[i] {
                case .heading(let text): formatted(text).font(.title3.bold())
                case .prose(let text): formatted(text).lineSpacing(4)
                case .code(let language, let code): CodeBlock(title: language, text: code)
                }
            }
        }.textSelection(.enabled)
            .environment(\.openURL, OpenURLAction { url in
                ["http", "https"].contains(url.scheme?.lowercased()) ? .systemAction : .discarded
            })
    }
}

// Inspecting output should preserve the reader’s position, even when the
// transcript normally follows new messages at the bottom.
private func inspection(_ binding: Binding<Bool>) -> Binding<Bool> {
    var transaction = Transaction()
    transaction.scrollContentOffsetAdjustmentBehavior = .disabled
    return binding.transaction(transaction)
}

private struct ToolCall: View {
    let entry: Entry
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ViewState private var expanded = false

    private var failure: Bool { entry.ok == false && !entry.stopped }

    private var action: (name: String, symbol: String) {
        switch entry.tool {
        case "bash": ("Command", "terminal")
        case "read": ("Read", "doc.text")
        case "write": ("Write", "doc.badge.plus")
        case "edit": ("Edit", "pencil")
        case "glob": ("Find files", "magnifyingglass")
        case "agent": ("Agent", "person.2")
        case "ask_user_question": ("Question", "questionmark.bubble")
        default: (entry.tool, "wrench.and.screwdriver")
        }
    }

    private var status: String {
        if entry.stopped { return "Stopped" }
        if case .exited(let code, _, _) = entry.shell, code != 0 { return "Exit \(code)" }
        if failure { return "Failed" }
        if case .started = entry.shell { return "Started in background" }
        return entry.ok == nil ? "Running" : "Completed"
    }

    var body: some View {
        let args = (try? JSONSerialization.jsonObject(with: Data(entry.text.utf8))) as? [String: Any]
        let command = args?["command"] as? String
        let summary = command ?? args?["path"] as? String ?? args?["pattern"] as? String ?? args?["task"] as? String ?? ""
        DisclosureGroup(isExpanded: inspection($expanded)) {
            if expanded {
                VStack(alignment: .leading, spacing: 12) {
                    if let command {
                        ToolText(title: "Command", text: command)
                    } else if !entry.text.isEmpty {
                        ToolText(title: "Arguments", text: entry.text)
                    }
                    if let edit = entry.edit {
                        Text(edit.path).fontWeight(.medium).textSelection(.enabled)
                        ForEach(edit.hunks.indices, id: \.self) { i in diff(edit.hunks[i]) }
                    }
                    result
                }.padding(12).frame(maxWidth: .infinity, alignment: .leading)
                    .background(.primary.opacity(0.045), in: .rect(cornerRadius: 12))
                    .padding(.top, 5)
            }
        } label: {
            Button { inspection($expanded).wrappedValue.toggle() } label: {
                HStack(spacing: 8) {
                    Image(systemName: action.symbol).foregroundStyle(.secondary)
                    Text(action.name).fontWeight(.medium).fixedSize()
                    Text(verbatim: summary).font(.system(.callout, design: .monospaced))
                        .foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle)
                    Spacer(minLength: 0)
                    outcome.fixedSize()
                }.frame(minHeight: 28).contentShape(Rectangle())
            }.buttonStyle(RowButton())
                .accessibilityLabel("\(action.name) \(summary)")
                .accessibilityValue(status)
                .help(expanded ? "Hide details" : "Show details")
                .contextMenu {
                    if let command { Button("Copy Command") { copyText(command) } }
                    if !entry.text.isEmpty { Button("Copy Arguments") { copyText(entry.text) } }
                    if !entry.output.isEmpty { Button("Copy Raw Result") { copyText(entry.output) } }
                }
        }.animation(reduceMotion ? nil : .smooth(duration: 0.18), value: expanded)
    }

    @ViewBuilder private var outcome: some View {
        if entry.ok == nil {
            ProgressView().controlSize(.small).accessibilityLabel("Running")
        } else if failure {
            Label(status, systemImage: "exclamationmark.triangle").font(.callout).foregroundStyle(.red)
        } else if entry.stopped {
            Label(status, systemImage: "stop.circle").font(.callout).foregroundStyle(.secondary)
        } else if case .started = entry.shell {
            Label(status, systemImage: "rectangle.on.rectangle").font(.callout).foregroundStyle(.secondary)
        } else {
            Image(systemName: "checkmark").font(.callout.weight(.medium)).foregroundStyle(.secondary)
                .accessibilityLabel(status)
        }
    }

    @ViewBuilder private var result: some View {
        switch entry.shell {
        case .exited(let code, let out, let err):
            Divider()
            if !out.isEmpty { ToolText(title: "Standard output", text: out) }
            if !err.isEmpty { ToolText(title: "Standard error", text: err) }
            HStack {
                Text("Exit code \(code)")
                if out.isEmpty && err.isEmpty { Text("· No output") }
            }.font(.callout).foregroundStyle(.secondary)
        case .started(let pid, let file):
            Divider()
            ToolText(title: "Output file · PID \(pid)", text: file)
        case nil:
            if !entry.output.isEmpty {
                Divider()
                ToolText(title: failure ? "Error" : "Output", text: entry.output)
            } else if entry.ok == nil {
                Text("Waiting for result…").font(.callout).foregroundStyle(.secondary)
            }
        }
    }

    private func diff(_ hunk: Edit.Hunk) -> some View {
        ScrollView(.horizontal) {
            VStack(alignment: .leading, spacing: 1) {
                Text("@@ -\(hunk.oldStart) +\(hunk.newStart) @@").foregroundStyle(.secondary)
                ForEach(hunk.lines.indices, id: \.self) { index in
                    let line = hunk.lines[index]
                    let color: Color = line.hasPrefix("+") ? .green : line.hasPrefix("-") ? .red : .clear
                    Text(verbatim: line).frame(maxWidth: .infinity, alignment: .leading).background(color.opacity(0.14))
                }
            }.fixedSize().font(.system(size: 13, design: .monospaced)).textSelection(.enabled)
        }
    }
}

// Bound the preview, not the clipboard. Keep one vertical scroll surface so
// the gesture that moves through the conversation never gets trapped in a log.
private struct ToolText: View {
    let title: String
    let text: String
    @ViewState private var showAll = false

    var body: some View {
        let visible = text.last == "\n" ? text.dropLast() : text[...]
        let prefix = visible.prefix(4000)
        let lines = prefix.split(separator: "\n", maxSplits: 10, omittingEmptySubsequences: false)
        let truncated = lines.count > 10 || prefix.endIndex != visible.endIndex
        VStack(alignment: .leading, spacing: 5) {
            HStack {
                Text(title).fontWeight(.medium)
                Spacer()
                if truncated {
                    Button(showAll ? "Show Less" : "Show All") {
                        inspection($showAll).wrappedValue.toggle()
                    }.buttonStyle(.borderless)
                }
                CopyButton(text: text).accessibilityLabel("Copy \(title)")
            }.font(.callout).foregroundStyle(.secondary)
            ScrollView(.horizontal) {
                Text(verbatim: truncated && !showAll ? lines.prefix(10).joined(separator: "\n") + "…" : String(visible))
                    .font(.system(size: 12, design: .monospaced)).lineSpacing(3).textSelection(.enabled).fixedSize()
            }
        }
    }
}
