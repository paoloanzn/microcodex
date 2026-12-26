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
            Text(entry.text).font(.system(size: 15)).lineSpacing(3).textSelection(.enabled)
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

private struct ToolCall: View {
    let entry: Entry
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ViewState private var expanded = false

    var body: some View {
        let args = json(entry.text)
        VStack(alignment: .leading, spacing: 10) {
            Button { withAnimation(reduceMotion ? nil : .smooth(duration: 0.2)) { expanded.toggle() } } label: {
                HStack(spacing: 8) {
                    if let ok = entry.ok {
                        Image(systemName: ok ? "checkmark.circle" : "exclamationmark.circle")
                            .foregroundStyle(ok ? Color.secondary : Color.red)
                    } else { ProgressView().controlSize(.small) }
                    Text(entry.tool).fontWeight(.medium)
                    Text(args?["command"] as? String ?? args?["path"] as? String ?? args?["pattern"] as? String ?? "")
                        .lineLimit(1).font(.system(.callout, design: .monospaced)).foregroundStyle(.secondary)
                    Spacer()
                    Image(systemName: "chevron.right").font(.caption).foregroundStyle(.secondary)
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                }.contentShape(Rectangle())
            }.buttonStyle(.plain)
            if expanded {
                if !entry.text.isEmpty {
                    if let command = args?["command"] as? String, args?.count == 1 {
                        CodeBlock(title: "Command", text: command)
                    } else {
                        CodeBlock(title: "Arguments", text: entry.text)
                    }
                }
                if let edit = entry.edit {
                    Text(edit.path).fontWeight(.medium).textSelection(.enabled)
                    ForEach(edit.hunks.indices, id: \.self) { i in diff(edit.hunks[i]) }
                }
                if !entry.output.isEmpty {
                    if let result = json(entry.output), let code = result["exit_code"] as? Int {
                        CodeBlock(title: "Exit \(code)", text: ["stdout", "stderr"].compactMap { result[$0] as? String }
                            .filter { !$0.isEmpty }.joined(separator: "\n"))
                    } else { CodeBlock(title: "Output", text: entry.output) }
                }
            }
        }.padding(.vertical, 4)
    }

    private func json(_ text: String) -> [String: Any]? {
        guard text.first == "{" else { return nil }
        return try? JSONSerialization.jsonObject(with: Data(text.utf8)) as? [String: Any]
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
