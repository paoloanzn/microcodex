// SPDX-License-Identifier: Apache-2.0
import SwiftUI

// Use the State property wrapper even on SDKs whose macro plugin ships only with Xcode.
typealias ViewState<Value> = SwiftUI.State<Value>

@main
struct MicroCodexApp: App {
    @ViewState private var session = Session()

    var body: some Scene {
        Window("MicroCodex", id: "chat") {
            Workspace(session: session)
                .frame(minWidth: 720, minHeight: 500)
                .onAppear {
                    NSApp.setActivationPolicy(.regular)
                    NSApp.activate(ignoringOtherApps: true)
                }
                .onDisappear { session.stop() }
                .onReceive(NotificationCenter.default.publisher(for: NSApplication.willTerminateNotification)) { _ in
                    session.stop()
                }
        }
        .defaultSize(width: 1080, height: 760)
        .commands {
            SidebarCommands()
            CommandGroup(replacing: .newItem) {
                Button("New Chat") { session.run("/new") }.keyboardShortcut("n")
                    .disabled(!session.ready || session.busy)
                Button("Open Folder…") { session.chooseFolder() }.keyboardShortcut("o")
                    .disabled(!session.canSwitch)
                Button("Choose MicroCodex Executable…") { session.chooseExecutable() }
                    .disabled(!session.canSwitch)
            }
            CommandMenu("Chat") {
                Button("Focus Composer") { session.focusRequest += 1 }.keyboardShortcut("l")
                Button("Commands") { session.draft = "/"; session.focusRequest += 1 }
                    .keyboardShortcut("k").disabled(!session.ready || !session.draft.isEmpty)
                Button("Interrupt") { session.interrupt() }.keyboardShortcut(".").disabled(!session.busy)
                Divider()
                ForEach(session.commands) { command in
                    Button(command.line) { session.run(command.line) }.disabled(!session.available(command))
                }
            }
        }
    }
}

private extension Session {
    func chooseFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.prompt = "Open Folder"
        panel.message = "Choose a trusted folder. MicroCodex can edit files and run commands with your permissions."
        if panel.runModal() == .OK, let url = panel.url { start(folder: url) }
    }

    func chooseExecutable() {
        let panel = NSOpenPanel()
        panel.showsHiddenFiles = true
        panel.message = "Choose a trusted microcodex executable that supports serve."
        if panel.runModal() == .OK, let url = panel.url {
            UserDefaults.standard.set(url.path, forKey: "executable")
            if let folder { start(folder: folder) }
        }
    }
}

extension View {
    // Use glass for floating controls; transcript and sidebar rows stay flat.
    @ViewBuilder func floatingSurface(radius: CGFloat) -> some View {
        let shape = RoundedRectangle(cornerRadius: radius, style: .continuous)
        if #available(macOS 26, *) {
            glassEffect(.regular, in: shape)
        } else {
            background(.regularMaterial, in: shape)
                .overlay(shape.strokeBorder(.primary.opacity(0.1)))
                .shadow(color: .black.opacity(0.09), radius: 8, y: 3)
        }
    }
}

private struct Workspace: View {
    @Bindable var session: Session
    @ViewState private var chosenCommand: String?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        NavigationSplitView {
            Sidebar(session: session)
                .navigationSplitViewColumnWidth(min: 200, ideal: 240, max: 320)
        } detail: {
            Group {
                if session.folder == nil { welcome }
                else if session.failure == nil && !session.ready {
                    ProgressView("Connecting to MicroCodex…").controlSize(.small)
                } else if let failure = session.failure {
                    VStack {
                        if !session.entries.isEmpty { Transcript(session: session) }
                        disconnected(failure)
                    }
                } else { chat }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .navigationTitle(session.folder?.lastPathComponent ?? "Projects")
            .toolbar { toolbar }
            // File restore options can follow a rewind/fork selection immediately.
            .sheet(item: $session.picker, onDismiss: {
                if let chosenCommand { session.run(chosenCommand) }
                chosenCommand = nil
            }) { options in
                CommandPicker(session: session, choices: options) { chosenCommand = $0 }
            }
            .sheet(isPresented: $session.questionsVisible) { Questions(session: session) }
        }
        // A single canvas beneath both columns, including the title bar and the
        // area revealed as the system moves the sidebar in and out.
        .containerBackground(.background, for: .window)
    }

    @ViewBuilder private var chat: some View {
        let content = ZStack {
            Transcript(session: session)
                .id(session.conversation)
                .transition(reduceMotion ? .identity : .opacity)
            if session.entries.isEmpty && !session.runningTurn {
                Suggestions(session: session)
                    .transition(reduceMotion ? .identity : .opacity.combined(with: .offset(y: 6)))
            }
        }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.16), value: session.conversation)
        .animation(reduceMotion ? nil : .smooth(duration: 0.22), value: session.entries.isEmpty)
        if #available(macOS 26, *) {
            content.safeAreaBar(edge: .bottom, spacing: 0) { composer }
                .scrollEdgeEffectStyle(.soft, for: .vertical)
        } else {
            content.safeAreaInset(edge: .bottom, spacing: 0) { composer }
        }
    }

    private var composer: some View {
        Composer(session: session).frame(maxWidth: 744).padding(.horizontal, 20).padding(.bottom, 16)
    }

    private var welcome: some View {
        ContentUnavailableView {
            Label("Open a Project", systemImage: "folder")
        } description: {
            Text("Choose a trusted folder to start or resume a chat. MicroCodex can run commands and edit files here.")
                .frame(maxWidth: 320)
        } actions: {
            Button("Open Folder…") { session.chooseFolder() }.controlSize(.large)
        }
    }

    private func disconnected(_ failure: String) -> some View {
        VStack(spacing: 16) {
            Text(failure).textSelection(.enabled).multilineTextAlignment(.center)
            HStack {
                Button("Choose Executable…") { session.chooseExecutable() }
                if let folder = session.folder {
                    Button("Reconnect") { session.start(folder: folder, resume: session.title.isEmpty ? nil : session.conversation) }
                        .buttonStyle(.borderedProminent)
                }
            }
        }.padding(28)
    }

    @ToolbarContentBuilder private var toolbar: some ToolbarContent {
        ToolbarItem(placement: .primaryAction) {
            Button("Open Folder…", systemImage: "folder.badge.plus") { session.chooseFolder() }
                .disabled(!session.canSwitch).help("Open Folder (⌘O)")
        }
        if session.ready {
            if let count = session.status?.backgroundCommands, count > 0 {
                ToolbarItem {
                    Button { session.run("/ps") } label: {
                        Label("\(count)", systemImage: "terminal").labelStyle(.titleAndIcon)
                    }.help("Background commands")
                }
            }
            ToolbarItem(placement: .primaryAction) {
                Button("New Chat", systemImage: "square.and.pencil") { session.run("/new") }
                    .disabled(session.busy).help("New Chat (⌘N)")
            }
            ToolbarItem(placement: .primaryAction) {
                Menu("More", systemImage: "ellipsis") {
                    if !session.pullRequest.isEmpty {
                        Button("Copy \(session.pullRequest)") { copyText(session.pullRequest) }
                    }
                    Button("Copy Conversation ID") { copyText(session.conversation) }
                    Button("Refresh Chats", systemImage: "arrow.clockwise") { session.refresh() }
                        .disabled(session.busy)
                    if let folder = session.folder {
                        Button("Show in Finder", systemImage: "folder") { NSWorkspace.shared.open(folder) }
                    }
                    Divider()
                    ForEach(session.commands.filter { ["fork", "rewind", "compact"].contains($0.name) }) { command in
                        Button(command.description) { session.run(command.line) }
                            .disabled(!session.available(command))
                    }
                }.menuIndicator(.hidden)
            }
        }
    }
}

private struct Sidebar: View {
    let session: Session
    @ViewState private var query = ""
    @ViewState private var projectsExpanded = true
    @FocusState private var searching: Bool

    private var selection: Binding<String?> {
        Binding(get: { session.ready ? session.currentChat : nil }, set: { command in
            guard let command, command != session.currentChat, session.ready, !session.busy else { return }
            query = ""
            searching = false
            session.run(command)
        })
    }

    var body: some View {
        let projects = session.recent.filter { query.isEmpty || ($0 as NSString).lastPathComponent.localizedStandardContains(query) }
        let chats = session.chats.filter { query.isEmpty || ($0.description ?? "").localizedStandardContains(query) }
        List(selection: selection) {
            if (query.isEmpty || !session.ready) && !projects.isEmpty {
                Section("Projects", isExpanded: $projectsExpanded) {
                    ForEach(projects, id: \.self) { path in
                        let active = session.folder?.path == path
                        let folder = URL(fileURLWithPath: path)
                        Button {
                            if active { NSWorkspace.shared.open(folder) }
                            else { session.start(folder: folder) }
                        } label: {
                            Label(folder.lastPathComponent, systemImage: active ? "folder.fill" : "folder")
                                .lineLimit(1).frame(maxWidth: .infinity, alignment: .leading).contentShape(Rectangle())
                        }
                        .buttonStyle(.plain).selectionDisabled()
                        .disabled(!active && !session.canSwitch).help(active ? "Show in Finder" : path)
                    }
                }
            }
            if session.ready {
                Section(query.isEmpty ? "Chats" : "Results") {
                    ForEach(chats, id: \.command) { option in
                        let name = option.description ?? "Untitled chat"
                        Text(name).lineLimit(1).tag(option.command)
                            .help(name).selectionDisabled(session.busy)
                    }
                }
            }
        }
        .listStyle(.sidebar)
        .searchable(text: $query, placement: .sidebar, prompt: session.ready ? "Search chats" : "Search projects")
        .searchFocused($searching)
        .overlay {
            if !query.isEmpty && (session.ready ? chats.isEmpty : projects.isEmpty) {
                ContentUnavailableView.search(text: query)
            }
        }
        .onChange(of: session.folder) { query = "" }
    }
}

struct RowButton: ButtonStyle {
    @ViewState private var hovered = false
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .background(.primary.opacity(configuration.isPressed ? 0.1 : hovered ? 0.05 : 0), in: .rect(cornerRadius: 10))
            .onHover { hovered = $0 }
            .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovered)
    }
}
