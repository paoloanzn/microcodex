// SPDX-License-Identifier: Apache-2.0
import SwiftUI

struct Composer: View {
    @Bindable var session: Session
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @FocusState private var focused: Bool
    @ViewState private var selection = 0
    @ViewState private var recalled: Int?
    @ViewState private var dismissed = false

    private var matches: [Command] {
        guard !dismissed, session.draft.hasPrefix("/") else { return [] }
        return session.commands.filter { $0.line.hasPrefix(session.draft) }
    }

    private var canSend: Bool {
        if let command = session.command(for: session.draft) { return session.available(command) }
        return session.canChat && !session.draft.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    var body: some View {
        if #available(macOS 26, *) {
            GlassEffectContainer(spacing: 6) { input }
        } else { input }
    }

    private var input: some View {
        VStack(spacing: 8) {
            if !session.questions.isEmpty {
                Button("Answer questions", systemImage: "questionmark.bubble") { session.questionsVisible = true }
            }
            if !matches.isEmpty { completions }
            HStack(alignment: .bottom, spacing: 8) {
                commands
                TextField(session.runningTurn ? "Steer this turn…" : "Ask anything…", text: $session.draft, axis: .vertical)
                    .lineLimit(1...7).font(.system(size: 15)).textFieldStyle(.plain).focused($focused)
                    .onSubmit { sendSelection() }
                    .onKeyPress(.return, phases: .down) { key in
                        guard !key.modifiers.contains(.shift) && !key.modifiers.contains(.option) else { return .ignored }
                        sendSelection()
                        return .handled
                    }
                    .onKeyPress(.upArrow) { move(-1) }.onKeyPress(.downArrow) { move(1) }
                    .onKeyPress(.tab) {
                        guard matches.indices.contains(selection) else { return .ignored }
                        session.draft = matches[selection].line + " "
                        return .handled
                    }
                    .onKeyPress(.escape) {
                        if !matches.isEmpty { dismissed = true }
                        else if session.busy { session.interrupt() }
                        else { return .ignored }
                        return .handled
                    }
                    .onChange(of: session.draft) {
                        selection = 0
                        dismissed = false
                        if let recalled, session.entries.indices.contains(recalled), session.entries[recalled].text != session.draft {
                            self.recalled = nil
                        }
                    }
                    .padding(.vertical, 7)
                    .frame(minWidth: 118, minHeight: 34, alignment: .leading)
                if let status = session.status { settings(status) }
                actions
            }
            .buttonStyle(.plain)
            .padding(8)
            .floatingSurface(radius: 25)
            .onAppear { focused = true }
            .onChange(of: session.focusRequest) { focused = true; recalled = nil }
        }
        .animation(reduceMotion ? nil : .smooth(duration: 0.18), value: matches.isEmpty)
    }

    private var commands: some View {
        Menu {
            ForEach(session.commands) { command in
                Button("\(command.line)   \(command.description)") { session.run(command.line) }
                    .disabled(!session.available(command))
            }
        } label: {
            Image(systemName: "plus").font(.title3).frame(width: 34, height: 34)
        }.menuStyle(.borderlessButton).menuIndicator(.hidden).frame(width: 34, height: 34)
            .help("Commands (⌘K)").accessibilityLabel("Commands")
    }

    private func settings(_ status: Status) -> some View {
        Menu {
            Button("Model: \(status.model)") { session.run("/model") }
            Button("Reasoning: \(status.effort.capitalized)") { session.run("/effort") }
            Button("Context: \(status.contextPercent)% used") { session.run("/context") }
        } label: {
            HStack(spacing: 5) {
                Text(status.model).font(.callout.weight(.medium)).lineLimit(1).truncationMode(.middle)
                Image(systemName: "chevron.down").font(.caption2.weight(.semibold))
            }.frame(maxWidth: 122, minHeight: 34)
        }
        .menuStyle(.borderlessButton).menuIndicator(.hidden).disabled(session.busy)
        .frame(minWidth: 72, maxWidth: 122, minHeight: 34)
        .help("\(status.model) · \(status.effort.capitalized) · \(status.contextPercent)% context used")
        .accessibilityLabel("Model and reasoning settings")
    }

    private var actions: some View {
        let stop = session.runningTurn && session.draft.isEmpty
        return HStack(spacing: 6) {
            if session.runningTurn && !stop {
                Button("Interrupt", systemImage: "stop.fill") { session.interrupt() }
                    .labelStyle(.iconOnly).frame(width: 28, height: 34).help("Interrupt (Esc)")
                    .transition(.opacity)
            }
            Button {
                if stop { session.interrupt() }
                else { sendSelection(); focused = true }
            } label: {
                Image(systemName: stop ? "stop.fill" : "arrow.up")
                    .contentTransition(reduceMotion ? .identity : .symbolEffect(.replace))
                    .font(.system(size: stop ? 13 : 17, weight: .semibold))
                    .foregroundStyle(.background).frame(width: 34, height: 34)
                    .background(stop || canSend ? Color.primary : Color.secondary.opacity(0.45), in: Circle())
                    .contentShape(Circle())
            }.disabled(!stop && !canSend)
                .help(stop ? "Interrupt (Esc)" : "Send (Return) · New line (Shift-Return)")
                .accessibilityLabel(stop ? "Interrupt" : session.runningTurn ? "Steer" : "Send")
        }
        .animation(reduceMotion ? nil : .smooth(duration: 0.2), value: stop)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: canSend)
    }

    private func sendSelection() {
        if matches.indices.contains(selection) { choose(matches[selection]) }
        else if canSend { session.submit() }
    }

    private func choose(_ command: Command) {
        guard session.available(command) else { return }
        session.draft = command.line
        session.submit()
        focused = true
    }

    private func move(_ step: Int) -> KeyPress.Result {
        if !matches.isEmpty {
            selection = (selection + step + matches.count) % matches.count
        } else {
            guard session.draft.isEmpty || recalled != nil else { return .ignored }
            let entries = session.entries
            var index = (recalled ?? entries.count) + step
            while entries.indices.contains(index) && entries[index].kind != .user { index += step }
            guard index >= 0 else { return .handled }
            recalled = entries.indices.contains(index) ? index : nil
            session.draft = recalled.map { entries[$0].text } ?? ""
        }
        return .handled
    }

    private var completions: some View {
        ScrollViewReader { proxy in
            ScrollView {
                VStack(spacing: 2) {
                    ForEach(Array(matches.enumerated()), id: \.element.id) { index, command in
                        Button { choose(command) } label: {
                            HStack {
                                Text(command.line).fontWeight(.medium)
                                if let arguments = command.arguments { Text(arguments).foregroundStyle(.secondary) }
                                Spacer()
                                Text(command.description).foregroundStyle(.secondary).lineLimit(1)
                            }.padding(9).background(Color.primary.opacity(selection == index ? 0.12 : 0), in: .rect(cornerRadius: 9))
                        }.buttonStyle(RowButton()).disabled(!session.available(command)).id(index)
                    }
                }.padding(6)
            }.frame(height: min(185, CGFloat(matches.count) * 38 + 12))
                .floatingSurface(radius: 18)
                .transition(reduceMotion ? .identity : .opacity.combined(with: .offset(y: 8)))
                .onChange(of: selection) { proxy.scrollTo(selection) }
        }
    }
}

struct Suggestions: View {
    let session: Session
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
        VStack(spacing: 20) {
            Text("What would you like to do?").font(.title.weight(.semibold))
            if session.draft.isEmpty {
                ViewThatFits(in: .horizontal) {
                    HStack(spacing: 8) { starters }
                    VStack(spacing: 6) { starters }
                }.transition(.opacity)
            }
        }.padding(16)
            .animation(reduceMotion ? nil : .smooth(duration: 0.18), value: session.draft.isEmpty)
    }

    @ViewBuilder private var starters: some View {
        starter("Explore code", "map", "Explain how this project works and show me its main entry points.")
        starter("Review changes", "text.badge.checkmark", "Review the current changes for bugs and missing tests.")
        starter("Find a bug", "ladybug", "Find a reproducible bug in this project. Show me the evidence before making changes.")
    }

    private func starter(_ title: String, _ symbol: String, _ prompt: String) -> some View {
        Button { session.draft = prompt; session.focusRequest += 1 } label: {
            Label(title, systemImage: symbol)
        }.buttonStyle(.bordered).controlSize(.large).fixedSize()
    }
}
