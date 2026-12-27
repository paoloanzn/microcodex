// SPDX-License-Identifier: Apache-2.0
import SwiftUI
import UniformTypeIdentifiers

struct Composer: View {
    @Bindable var session: Session
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @FocusState private var focused: Bool
    @ViewState private var cursor: Int?
    @ViewState private var recalled: Int?
    @ViewState private var dismissed = false
    @ViewState private var choosingImages = false

    private var matches: [Command] {
        guard session.picker == nil, !dismissed, session.draft.hasPrefix("/") else { return [] }
        return session.commands.filter { $0.line.hasPrefix(session.draft) }
    }

    private var selection: Int { cursor ?? session.picker?.initialSelection ?? 0 }
    private var rowCount: Int { session.picker?.options.count ?? matches.count }

    private var canSend: Bool {
        if let options = session.picker?.options {
            return options.indices.contains(selection) && enabled(options[selection])
        }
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
            if rowCount > 0 { completions }
            VStack(alignment: .leading, spacing: 3) {
                if !session.images.isEmpty { attachments }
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
                        if session.picker != nil { session.picker = nil }
                        else if !matches.isEmpty { dismissed = true }
                        else if session.busy { session.interrupt() }
                        else { return .ignored }
                        return .handled
                    }
                    .onChange(of: session.draft) {
                        cursor = nil
                        dismissed = false
                        if let recalled, session.entries.indices.contains(recalled), session.entries[recalled].text != session.draft {
                            self.recalled = nil
                        }
                    }
                    .padding(.horizontal, 11).padding(.top, 6)
                    .frame(maxWidth: .infinity, minHeight: 28, alignment: .leading)
                HStack(spacing: 8) {
                    Button("Attach images", systemImage: "paperclip") { choosingImages = true }
                        .labelStyle(.iconOnly).frame(width: 22, height: 30).help("Attach images")
                    if let status = session.status { settings(status) }
                    actions
                }.padding(.leading, 7)
            }
            .buttonStyle(.plain)
            .padding(8)
            .floatingSurface(radius: 25)
            .dropDestination(for: URL.self) { files, _ in
                session.images += files.filter(\.isFileURL)
                return true
            }
            .fileImporter(isPresented: $choosingImages, allowedContentTypes: [.png, .jpeg, .gif, .webP],
                          allowsMultipleSelection: true) { result in
                session.images += (try? result.get()) ?? []
                focused = true
            }
            .onAppear { focused = true }
            .onChange(of: session.focusRequest) { focused = true; recalled = nil }
        }
        .onChange(of: session.picker?.id) { cursor = nil }
        .animation(reduceMotion ? nil : .smooth(duration: 0.18), value: rowCount > 0)
    }

    private var attachments: some View {
        ScrollView(.horizontal) {
            HStack(spacing: 6) {
                ForEach(Array(session.images.enumerated()), id: \.offset) { index, image in
                    Button("[Image #\(index + 1)] \(image.lastPathComponent)", systemImage: "xmark") {
                        session.images.remove(at: index)
                    }.padding(.horizontal, 8).frame(height: 26).background(.primary.opacity(0.06), in: .capsule).help("Remove")
                }
            }
        }.scrollIndicators(.never).font(.callout).padding(.horizontal, 9).padding(.top, 4)
    }

    private func settings(_ status: Status) -> some View {
        let effort = status.effort == "xhigh" ? "Extra High" : status.effort.capitalized
        return HStack(spacing: 3) {
            setting("/model", label: "Model", value: status.model) {
                Text(status.model).fontWeight(.medium).truncationMode(.middle)
            }
            Text("·").accessibilityHidden(true)
            setting("/effort", label: "Reasoning effort", value: effort) {
                Text(effort)
            }.fixedSize()
            Spacer(minLength: 4)
            setting("/context", label: "Context window", value: status.contextSummary) {
                HStack(spacing: 6) {
                    Gauge(value: status.contextFraction) { Text("Context used") }
                        .gaugeStyle(ContextRing()).frame(width: 15, height: 15)
                        .animation(reduceMotion ? nil : .smooth(duration: 0.25), value: status.contextFraction)
                    if let window = status.contextWindowTokens, window > 0 {
                        Text(window, format: .number.notation(.compactName).precision(.significantDigits(1...4)))
                    } else {
                        Text("\(status.contextPercent)%")
                    }
                }.monospacedDigit()
            }.fixedSize()
        }.font(.callout).lineLimit(1).foregroundStyle(.secondary)
    }

    private func setting(_ command: String, label: String, value: String,
                         @ViewBuilder content: () -> some View) -> some View {
        Button {
            if let option = session.picker?.options.first, session.command(for: option.command)?.line == command {
                session.picker = nil
            } else { session.run(command) }
            focused = true
        } label: {
            content().padding(.horizontal, 4).frame(minHeight: 30).contentShape(Rectangle())
        }
        .buttonStyle(RowButton())
        .disabled(session.busy)
        .help(command == "/context" ? value : "\(label): \(value) (\(command))")
        .accessibilityLabel(label).accessibilityValue(value)
        .accessibilityHint("Show options")
    }

    private var actions: some View {
        let choosing = session.picker != nil
        let stop = session.runningTurn && session.draft.isEmpty && !choosing
        let action = stop ? "Interrupt" : choosing ? "Choose" : session.runningTurn ? "Steer" : "Send"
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
                Image(systemName: stop ? "stop.fill" : choosing ? "return" : "arrow.up")
                    .contentTransition(reduceMotion ? .identity : .symbolEffect(.replace))
                    .font(.system(size: stop ? 13 : 17, weight: .semibold))
                    .foregroundStyle(.background).frame(width: 34, height: 34)
                    .background(stop || canSend ? Color.primary : Color.secondary.opacity(0.45), in: Circle())
                    .contentShape(Circle())
            }.disabled(!stop && !canSend)
                .help(stop ? "Interrupt (Esc)" : choosing ? "Choose (Return)" : "\(action) (Return) · New line (Shift-Return)")
                .accessibilityLabel(action)
        }
        .animation(reduceMotion ? nil : .smooth(duration: 0.2), value: stop)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.15), value: canSend)
    }

    private func sendSelection() {
        if let options = session.picker?.options {
            if options.indices.contains(selection) { session.run(options[selection].command) }
        } else if matches.indices.contains(selection) { choose(matches[selection]) }
        else if canSend { session.submit() }
    }

    private func choose(_ command: Command) {
        guard session.available(command) else { return }
        session.draft = command.line
        session.submit()
        focused = true
    }

    private func move(_ step: Int) -> KeyPress.Result {
        let count = rowCount
        if count > 0 {
            cursor = (selection + step + count) % count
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

    private func enabled(_ option: Choices.Option) -> Bool {
        guard let command = session.command(for: option.command) else { return false }
        return session.available(command)
    }

    private var completions: some View {
        VStack(spacing: 0) {
            if let picker = session.picker {
                HStack {
                    Text(picker.title).font(.callout.weight(.medium)).foregroundStyle(.secondary)
                    Spacer()
                    Button("Dismiss", systemImage: "xmark.circle.fill") { session.picker = nil; focused = true }
                        .labelStyle(.iconOnly).buttonStyle(.borderless).help("Dismiss (Esc)")
                }.padding(.horizontal, 15).padding(.top, 10)
            }
            ScrollViewReader { proxy in
                ScrollView {
                    LazyVStack(spacing: 2) {
                        if let picker = session.picker {
                            ForEach(picker.options.indices, id: \.self) { index in
                                let option = picker.options[index]
                                row(index, option.label, detail: option.description) {
                                    session.run(option.command)
                                    focused = true
                                }.disabled(!enabled(option))
                            }
                        } else {
                            ForEach(Array(matches.enumerated()), id: \.offset) { index, command in
                                row(index, command.line, arguments: command.arguments, detail: command.description) {
                                    choose(command)
                                }.disabled(!session.available(command))
                            }
                        }
                    }.padding(.horizontal, 6)
                }.frame(height: CGFloat(min(5, rowCount)) * 38 - 2)
                    .padding(.vertical, 6)
                    .onChange(of: selection, initial: true) { proxy.scrollTo(selection) }
            }.id(session.picker?.id)
        }.floatingSurface(radius: 18)
            .transition(reduceMotion ? .identity : .opacity.combined(with: .offset(y: 8)))
    }

    private func row(_ index: Int, _ title: String, arguments: String? = nil, detail: String?,
                     perform: @escaping () -> Void) -> some View {
        Button(action: perform) {
            HStack {
                Text(title).fontWeight(.medium).layoutPriority(1)
                if let arguments { Text(arguments).foregroundStyle(.secondary) }
                Spacer(minLength: 4)
                if detail == "current", session.picker?.title == "Model" || session.picker?.title == "Reasoning effort" {
                    Image(systemName: "checkmark").fontWeight(.semibold).accessibilityLabel("Current")
                } else if let detail {
                    Text(detail).foregroundStyle(.secondary)
                }
            }.lineLimit(1).padding(.horizontal, 10).frame(height: 36).contentShape(Rectangle())
                .background(.primary.opacity(selection == index ? 0.1 : 0), in: .rect(cornerRadius: 10))
        }.buttonStyle(RowButton()).accessibilityAddTraits(selection == index ? .isSelected : [])
            .help([title, detail].compactMap { $0 }.joined(separator: " · ")).id(index)
    }
}

private struct ContextRing: GaugeStyle {
    func makeBody(configuration: Configuration) -> some View {
        ZStack {
            Circle().stroke(lineWidth: 2).opacity(0.24)
            Circle().trim(from: 0, to: configuration.value)
                .stroke(style: StrokeStyle(lineWidth: 2, lineCap: .round))
                .rotationEffect(.degrees(-90))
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
