import SwiftUI

/// Scrollable monospaced log card used by the start screen and game screen.
struct InAppLogPanel: View {
    let lines: [String]
    var onCopy: (() -> Void)? = nil
    var onExport: (() -> Void)? = nil

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 6) {
                Image(systemName: "terminal")
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
                Text("Log")
                    .font(.headline)
                    .foregroundStyle(TMNFTheme.textPrimary)

                if !lines.isEmpty {
                    Text("\(lines.count)")
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(TMNFTheme.textTertiary)
                }

                Spacer(minLength: 4)

                if let onCopy {
                    actionButton("Copy", systemImage: "doc.on.doc", action: onCopy)
                }
                if let onExport {
                    actionButton("Export", systemImage: "square.and.arrow.up", action: onExport)
                }
            }

            if lines.isEmpty {
                Text("No log lines yet.")
                    .font(.caption.monospaced())
                    .foregroundStyle(TMNFTheme.textTertiary)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.vertical, 12)
            } else {
                // Only the newest lines are laid out. Passing the whole log to
                // SwiftUI recreated and diffed every row (up to 20k) on each
                // appended line, which stalled the display while playing.
                let visible = Array(lines.suffix(200))
                ScrollView {
                    LazyVStack(alignment: .leading, spacing: 4) {
                        ForEach(Array(visible.enumerated()), id: \.offset) { _, line in
                            Text(line)
                                .font(.caption.monospaced())
                                .foregroundStyle(TMNFTheme.textSecondary)
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                        }
                    }
                    .padding(.vertical, 2)
                }
            }
        }
        .padding(12)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surface)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
    }

    private func actionButton(_ title: String, systemImage: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Label(title, systemImage: systemImage)
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .padding(.horizontal, 10)
                .frame(minHeight: 34)
                .background(
                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                        .fill(TMNFTheme.surfaceStrong)
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                        .stroke(TMNFTheme.stroke, lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
    }
}
