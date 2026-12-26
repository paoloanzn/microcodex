// SPDX-License-Identifier: Apache-2.0
import SwiftUI

struct CommandPicker: View {
    let session: Session
    let choices: Choices
    let choose: (String) -> Void
    @ViewState private var selection: Int?

    init(session: Session, choices: Choices, choose: @escaping (String) -> Void) {
        self.choose = choose
        self.session = session
        self.choices = choices
        _selection = State(initialValue: choices.selected)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text(choices.title).font(.title2.bold())
            ScrollViewReader { reader in
                List(choices.options.indices, id: \.self, selection: $selection) { index in
                    let option = choices.options[index]
                    VStack(alignment: .leading, spacing: 4) {
                        Text(option.label).fontWeight(.medium)
                        if let detail = option.description { Text(detail).foregroundStyle(.secondary) }
                    }.padding(.vertical, 4).tag(index)
                }.onAppear { reader.scrollTo(choices.selected, anchor: .center) }
            }
            HStack {
                Spacer()
                Button("Cancel") { session.picker = nil }.keyboardShortcut(.cancelAction)
                Button("Choose") {
                    guard let option else { return }
                    choose(option.command)
                    session.picker = nil
                }.keyboardShortcut(.defaultAction).disabled(!enabled)
            }
        }.padding(24).frame(width: 480, height: min(475, 160 + CGFloat(choices.options.count) * 62))
    }

    private var option: Choices.Option? {
        guard let selection, choices.options.indices.contains(selection) else { return nil }
        return choices.options[selection]
    }
    private var enabled: Bool {
        guard let option, let command = session.command(for: option.command) else { return false }
        return session.available(command)
    }
}

struct Answer {
    var selected: Set<Int> = []
    var other = ""

    func text(for question: Question) -> String {
        let custom = other.trimmingCharacters(in: .whitespacesAndNewlines)
        if !custom.isEmpty && !question.multiSelect { return custom }
        var labels = question.options.indices.filter(selected.contains).map { question.options[$0].label }
        if !custom.isEmpty { labels.append(custom) }
        return labels.joined(separator: ", ")
    }
}

struct Questions: View {
    let session: Session
    @ViewState private var answers: [Answer]

    init(session: Session) {
        self.session = session
        _answers = State(initialValue: Array(repeating: Answer(), count: session.questions.count))
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text("A few details").font(.title2.bold())
            ScrollView {
                VStack(alignment: .leading, spacing: 24) {
                    ForEach(session.questions.indices, id: \.self) { i in
                        if answers.indices.contains(i) {
                            question(session.questions[i], answer: $answers[i])
                        }
                    }
                }.padding(4)
            }
            HStack {
                Button("Reply in chat") { session.questionsVisible = false }.keyboardShortcut(.cancelAction)
                Spacer()
                let replies = zip(answers, session.questions).map { $0.text(for: $1) }
                Button("Send answers") { session.answer(replies) }.keyboardShortcut(.defaultAction)
                    .disabled(!session.canChat || replies.contains("") || replies.count != session.questions.count)
            }
        }.padding(24).frame(width: 530, height: 480)
    }

    private func question(_ question: Question, answer: Binding<Answer>) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            if let header = question.header { Text(header).font(.callout.bold()).foregroundStyle(Color.primary) }
            Text(question.question).font(.headline).textSelection(.enabled)
            ForEach(question.options.indices, id: \.self) { index in
                let option = question.options[index]
                let selected = answer.wrappedValue.selected.contains(index)
                Button {
                    if question.multiSelect {
                        answer.wrappedValue.selected.formSymmetricDifference([index])
                    } else {
                        answer.wrappedValue.other = ""
                        answer.wrappedValue.selected = [index]
                    }
                } label: {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: question.multiSelect ? (selected ? "checkmark.square.fill" : "square") : (selected ? "circle.inset.filled" : "circle"))
                            .foregroundStyle(selected ? Color.primary : Color.secondary)
                        VStack(alignment: .leading) {
                            Text(option.label)
                            if let detail = option.description { Text(detail).foregroundStyle(.secondary) }
                        }
                        Spacer()
                    }.padding(10).background(.primary.opacity(0.045), in: .rect(cornerRadius: 10))
                }.buttonStyle(.plain)
            }
            TextField("Other…", text: answer.other, axis: .vertical).lineLimit(1...4)
                .onChange(of: answer.wrappedValue.other) {
                    if !question.multiSelect && !answer.wrappedValue.other.isEmpty { answer.wrappedValue.selected = [] }
                }
        }
    }
}
