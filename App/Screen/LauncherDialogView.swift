import SwiftUI
import UIKit

// 0.16.71: native launcher panel.
//
// Shows the TMNF launcher's Win32 dialog as a SwiftUI form. Buttons, check
// boxes, combos, edits, sliders and tab pages all send their values back to
// the launcher's own dialog code through GameScreenModel; the snapshot the
// launcher exports after each change drives this view.

struct LauncherDialogView: View {
    let snapshot: LauncherSnapshot
    let onButton: (LauncherControl) -> Void
    let onSelect: (LauncherControl, Int) -> Void
    let onText: (LauncherControl, String) -> Void
    let onTrack: (LauncherControl, Int) -> Void

    var body: some View {
        if let dialog = snapshot.activeDialog {
            let form = LauncherForm.build(from: snapshot, dialog: dialog)
            ZStack {
                TMNFTheme.background.ignoresSafeArea()
                VStack(spacing: 0) {
                    header(form)
                    ScrollView(showsIndicators: false) {
                        VStack(alignment: .leading, spacing: TMNFTheme.spacing) {
                            ForEach(form.tabs) { tab in
                                LauncherTabBar(tab: tab) { index in
                                    onSelect(tab.control, index)
                                }
                            }
                            ForEach(form.sections) { section in
                                LauncherSectionView(
                                    section: section,
                                    onButton: onButton,
                                    onSelect: onSelect,
                                    onText: onText,
                                    onTrack: onTrack
                                )
                            }
                        }
                        .frame(maxWidth: 720)
                        .frame(maxWidth: .infinity)
                        .padding(.horizontal, TMNFTheme.pagePadding)
                        .padding(.vertical, 12)
                    }
                    footer(form)
                }
            }
            .accessibilityIdentifier("launcher.panel")
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
    }

    private func header(_ form: LauncherForm) -> some View {
        HStack(spacing: 10) {
            VStack(alignment: .leading, spacing: 2) {
                Text(form.title)
                    .font(.title3.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textPrimary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.75)
                Text("TrackMania Launcher")
                    .font(.caption)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }
            Spacer(minLength: 8)
        }
        .padding(.horizontal, TMNFTheme.pagePadding)
        .padding(.top, 12)
        .padding(.bottom, 6)
    }

    private func footer(_ form: LauncherForm) -> some View {
        let ordered = orderedButtons(form.buttons)
        return LazyVGrid(
            columns: [GridItem(.adaptive(minimum: 118), spacing: 8)],
            spacing: 8
        ) {
            ForEach(ordered, id: \.hwnd) { button in
                LauncherFooterButton(button: button) {
                    onButton(button)
                }
            }
        }
        .frame(maxWidth: 720)
        .frame(maxWidth: .infinity)
        .padding(.horizontal, TMNFTheme.pagePadding)
        .padding(.top, 6)
        .padding(.bottom, 10)
        .background(TMNFTheme.surfaceStrong.ignoresSafeArea(edges: .bottom))
    }

    private func orderedButtons(_ buttons: [LauncherControl]) -> [LauncherControl] {
        let primary = buttons.filter(isPrimaryButton)
        let secondary = buttons.filter { !isPrimaryButton($0) }
        return primary + secondary
    }

    private func isPrimaryButton(_ control: LauncherControl) -> Bool {
        let title = control.text.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return ["play", "save", "ok", "start", "yes", "apply", "continue", "done"].contains(title)
    }
}

private struct LauncherFooterButton: View {
    let button: LauncherControl
    let action: () -> Void

    var body: some View {
        if isPrimary {
            styledButton.buttonStyle(.tmnfPrimaryFull)
                .disabled(!button.isEnabled)
                .opacity(button.isEnabled ? 1 : 0.5)
        } else {
            styledButton.buttonStyle(.tmnfSecondaryFull)
                .disabled(!button.isEnabled)
                .opacity(button.isEnabled ? 1 : 0.5)
        }
    }

    private var styledButton: some View {
        Button(action: action) {
            Text(button.text.isEmpty ? "#\(button.id)" : button.text)
                .lineLimit(2)
                .minimumScaleFactor(0.75)
                .multilineTextAlignment(.center)
        }
    }

    private var isPrimary: Bool {
        let title = button.text.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return ["play", "save", "ok", "start", "yes", "apply", "continue", "done"].contains(title)
    }
}

private struct LauncherTabBar: View {
    let tab: LauncherForm.Tab
    let onSelect: (Int) -> Void

    var body: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                ForEach(Array(tab.titles.enumerated()), id: \.offset) { index, title in
                    let selected = index == tab.selectedIndex
                    Button {
                        onSelect(index)
                    } label: {
                        Text(title.isEmpty ? "Tab \(index + 1)" : title)
                            .font(.subheadline.weight(selected ? .semibold : .regular))
                            .foregroundStyle(selected ? Color.white : TMNFTheme.textSecondary)
                            .padding(.horizontal, 14)
                            .frame(minHeight: TMNFTheme.minTap)
                            .background(
                                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner,
                                                 style: .continuous)
                                    .fill(selected ? TMNFTheme.accent : TMNFTheme.surface)
                            )
                            .overlay(
                                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner,
                                                 style: .continuous)
                                    .stroke(selected ? TMNFTheme.accent : TMNFTheme.stroke,
                                            lineWidth: 1)
                            )
                    }
                    .buttonStyle(.plain)
                    .disabled(!tab.control.isEnabled)
                }
            }
        }
    }
}

private struct LauncherSectionView: View {
    let section: LauncherForm.Section
    let onButton: (LauncherControl) -> Void
    let onSelect: (LauncherControl, Int) -> Void
    let onText: (LauncherControl, String) -> Void
    let onTrack: (LauncherControl, Int) -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            if let title = section.title, !title.isEmpty {
                TMNFSectionHeader(title: title)
            }
            VStack(alignment: .leading, spacing: 10) {
                ForEach(section.items) { item in
                    itemView(item)
                }
            }
            .tmnfCard(padding: 12)
        }
    }

    @ViewBuilder
    private func itemView(_ item: LauncherForm.Item) -> some View {
        switch item {
        case .toggle(let toggle):
            LauncherToggleRow(toggle: toggle) {
                onButton(toggle.control)
            }
        case .field(let field):
            switch field.control.kind {
            case "combo", "list":
                LauncherComboRow(field: field) { index in
                    onSelect(field.control, index)
                }
            case "edit":
                LauncherEditRow(field: field) { text in
                    onText(field.control, text)
                }
            default:
                LauncherValueRow(field: field)
            }
        case .slider(let slider):
            LauncherSliderRow(slider: slider) { value in
                onTrack(slider.control, value)
            }
        case .progress(let field):
            LauncherProgressRow(field: field)
        case .note(let note):
            Text(note.text)
                .font(.footnote)
                .foregroundStyle(TMNFTheme.textSecondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

private struct LauncherToggleRow: View {
    let toggle: LauncherForm.Toggle
    let onTap: () -> Void

    var body: some View {
        Button(action: onTap) {
            HStack(alignment: .center, spacing: 10) {
                Text(toggle.label.isEmpty ? "Option" : toggle.label)
                    .font(.subheadline)
                    .foregroundStyle(TMNFTheme.textPrimary)
                    .multilineTextAlignment(.leading)
                Spacer(minLength: 8)
                Image(systemName: symbol)
                    .font(.title3)
                    .foregroundStyle(toggle.control.isChecked ? TMNFTheme.accent : TMNFTheme.textSecondary)
            }
            .frame(minHeight: TMNFTheme.minTap)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(!toggle.control.isEnabled)
        .opacity(toggle.control.isEnabled ? 1 : 0.5)
    }

    private var symbol: String {
        if toggle.control.kind == "radio" {
            return toggle.control.isChecked ? "largecircle.fill.circle" : "circle"
        }
        return toggle.control.isChecked ? "checkmark.square.fill" : "square"
    }
}

private struct LauncherComboRow: View {
    let field: LauncherForm.Field
    let onSelect: (Int) -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            if !field.label.isEmpty {
                Text(field.label)
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
            }
            Menu {
                ForEach(Array(field.control.items.enumerated()), id: \.offset) { index, item in
                    Button {
                        onSelect(index)
                    } label: {
                        if index == field.control.sel {
                            Label(item, systemImage: "checkmark")
                        } else {
                            Text(item)
                        }
                    }
                }
            } label: {
                HStack(spacing: 8) {
                    Text(currentTitle)
                        .font(.subheadline)
                        .foregroundStyle(TMNFTheme.textPrimary)
                        .lineLimit(1)
                    Spacer(minLength: 4)
                    Image(systemName: "chevron.up.chevron.down")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textSecondary)
                }
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap)
                .background(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .fill(TMNFTheme.surface)
                )
                .overlay(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .stroke(TMNFTheme.stroke, lineWidth: 1)
                )
            }
            .disabled(!field.control.isEnabled || field.control.items.isEmpty)
            .opacity(field.control.isEnabled ? 1 : 0.5)
        }
    }

    private var currentTitle: String {
        let items = field.control.items
        if field.control.sel >= 0, field.control.sel < items.count {
            return items[field.control.sel]
        }
        if items.isEmpty {
            let text = field.control.text.trimmingCharacters(in: .whitespacesAndNewlines)
            return text.isEmpty ? "—" : text
        }
        return "Select…"
    }
}

private struct LauncherEditRow: View {
    let field: LauncherForm.Field
    let onCommit: (String) -> Void
    @State private var text: String
    @FocusState private var focused: Bool

    init(field: LauncherForm.Field, onCommit: @escaping (String) -> Void) {
        self.field = field
        self.onCommit = onCommit
        _text = State(initialValue: field.control.text)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            if !field.label.isEmpty {
                Text(field.label)
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
            }
            HStack(spacing: 8) {
                fieldBody
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(keyboardType)
                    .padding(.horizontal, 12)
                    .frame(minHeight: TMNFTheme.minTap)
                    .background(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .stroke(TMNFTheme.stroke, lineWidth: 1)
                    )
                    .focused($focused)
                    .disabled(!field.control.isEnabled)
                if let suffix = field.suffix, !suffix.isEmpty {
                    Text(suffix)
                        .font(.footnote)
                        .foregroundStyle(TMNFTheme.textSecondary)
                }
            }
        }
        .onChange(of: text) { newValue in
            if newValue != field.control.text {
                onCommit(newValue)
            }
        }
        .onChange(of: field.control.text) { newValue in
            if !focused && newValue != text {
                text = newValue
            }
        }
    }

    @ViewBuilder
    private var fieldBody: some View {
        if field.control.isPassword {
            SecureField("", text: $text)
        } else {
            TextField("", text: $text)
        }
    }

    private var keyboardType: UIKeyboardType {
        let lower = (field.label + " " + (field.suffix ?? "")).lowercased()
        if field.control.isPassword || lower.contains("network") || lower.contains("kbps")
            || lower.contains("parental") {
            return .numberPad
        }
        return .default
    }
}

private struct LauncherSliderRow: View {
    let slider: LauncherForm.Slider
    let onCommit: (Int) -> Void
    @State private var value: Double

    init(slider: LauncherForm.Slider, onCommit: @escaping (Int) -> Void) {
        self.slider = slider
        self.onCommit = onCommit
        _value = State(initialValue: Double(slider.control.track))
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                if !slider.label.isEmpty {
                    Text(slider.label)
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textSecondary)
                }
                Spacer()
                Text("\(Int(value.rounded()))")
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(TMNFTheme.textPrimary)
            }
            Slider(value: $value, in: low...high, step: step)
                .tint(TMNFTheme.accent)
                .disabled(!slider.control.isEnabled)
        }
        .frame(minHeight: TMNFTheme.minTap)
        .onChange(of: value) { newValue in
            let rounded = Int(newValue.rounded())
            if rounded != slider.control.track {
                onCommit(rounded)
            }
        }
        .onChange(of: slider.control.track) { newValue in
            if newValue != Int(value.rounded()) {
                value = Double(newValue)
            }
        }
    }

    private var low: Double { Double(slider.control.min) }
    private var high: Double { Double(max(slider.control.max, slider.control.min + 1)) }
    private var step: Double {
        slider.control.max > slider.control.min ? 1 : max(1, (high - low) / 100)
    }
}

private struct LauncherProgressRow: View {
    let field: LauncherForm.Field

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            if !field.label.isEmpty {
                Text(field.label)
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
            }
            if field.control.max > field.control.min {
                ProgressView(value: Double(field.control.track),
                             total: Double(field.control.max - field.control.min))
                    .tint(TMNFTheme.accent)
            } else {
                ProgressView()
                    .tint(TMNFTheme.accent)
            }
        }
    }
}

private struct LauncherValueRow: View {
    let field: LauncherForm.Field

    var body: some View {
        HStack(alignment: .firstTextBaseline) {
            if !field.label.isEmpty {
                Text(field.label)
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
            }
            Spacer(minLength: 8)
            Text(field.control.text)
                .font(.subheadline)
                .foregroundStyle(TMNFTheme.textPrimary)
        }
        .frame(minHeight: 28)
    }
}
