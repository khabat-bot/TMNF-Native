import SwiftUI

/// Pure scroll decision so panels that fit their container never scroll.
enum TMNFScrollPolicy {
    static func needsScroll(content: CGFloat, available: CGFloat) -> Bool {
        content > available + 1
    }
}

/// Content that only becomes a `ScrollView` when it is taller than its
/// container. Panels whose content fits stay fixed (no needless scrolling).
struct TMNFAdaptiveScroll<Content: View>: View {
    private let content: Content
    @State private var contentHeight: CGFloat = 0

    init(@ViewBuilder content: () -> Content) {
        self.content = content()
    }

    var body: some View {
        GeometryReader { geo in
            if TMNFScrollPolicy.needsScroll(content: contentHeight, available: geo.size.height) {
                ScrollView(showsIndicators: false) {
                    measured
                }
            } else {
                measured
            }
        }
    }

    private var measured: some View {
        content
            .background(
                GeometryReader { inner in
                    Color.clear.preference(key: TMNFContentHeightKey.self, value: inner.size.height)
                }
            )
            .onPreferenceChange(TMNFContentHeightKey.self) { height in
                contentHeight = height
            }
    }
}

private struct TMNFContentHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        value = max(value, nextValue())
    }
}

/// Shared design system for the app shell (`docs/agents/ui-design-rules.md`).
/// One dark game look: blue-black backdrop, translucent cards, one blue
/// accent, 8 pt spacing grid and 44 pt touch targets.
enum TMNFTheme {
    static let accent = Color(red: 0.26, green: 0.62, blue: 1.0)
    static let success = Color(red: 0.34, green: 0.82, blue: 0.45)
    static let warning = Color(red: 1.0, green: 0.72, blue: 0.25)
    static let danger = Color(red: 0.98, green: 0.36, blue: 0.36)

    static let textPrimary = Color.white
    static let textSecondary = Color.white.opacity(0.72)
    static let textTertiary = Color.white.opacity(0.52)

    static let surface = Color.white.opacity(0.07)
    static let surfaceStrong = Color.black.opacity(0.58)
    static let stroke = Color.white.opacity(0.14)
    static let strokeStrong = Color.white.opacity(0.28)

    static let cardCorner: CGFloat = 16
    static let controlCorner: CGFloat = 12
    static let pagePadding: CGFloat = 16
    static let spacing: CGFloat = 12
    static let minTap: CGFloat = 44

    static let background = LinearGradient(
        colors: [Color(red: 0.05, green: 0.06, blue: 0.09), Color(red: 0.10, green: 0.12, blue: 0.18)],
        startPoint: .top,
        endPoint: .bottom
    )
}

/// Full-screen dark backdrop, used by the start screen and sheets.
struct TMNFBackdrop: View {
    var body: some View {
        TMNFTheme.background.ignoresSafeArea()
    }
}

/// Translucent rounded card used for every grouped section.
struct TMNFCardModifier: ViewModifier {
    var padding: CGFloat = TMNFTheme.pagePadding

    func body(content: Content) -> some View {
        content
            .padding(padding)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                    .fill(TMNFTheme.surface)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                    .stroke(TMNFTheme.stroke, lineWidth: 1)
            )
    }
}

extension View {
    func tmnfCard(padding: CGFloat = TMNFTheme.pagePadding) -> some View {
        modifier(TMNFCardModifier(padding: padding))
    }
}

/// Small uppercase section label above a card.
struct TMNFSectionHeader: View {
    let title: String

    var body: some View {
        Text(title.uppercased())
            .font(.caption.weight(.semibold))
            .tracking(0.8)
            .foregroundStyle(TMNFTheme.textTertiary)
    }
}

/// Compact status chip: icon + short text (used in the top bar and cards).
struct TMNFStatusChip: View {
    let title: String
    let systemImage: String?
    let tint: Color

    init(_ title: String, systemImage: String? = nil, tint: Color = TMNFTheme.textSecondary) {
        self.title = title
        self.systemImage = systemImage
        self.tint = tint
    }

    var body: some View {
        HStack(spacing: 5) {
            if let systemImage {
                Image(systemName: systemImage)
                    .font(.caption2.weight(.semibold))
            }
            Text(title)
                .font(.caption.weight(.semibold))
                .lineLimit(1)
        }
        .foregroundStyle(tint)
        .padding(.horizontal, 9)
        .padding(.vertical, 5)
        .background(Capsule().fill(TMNFTheme.surfaceStrong))
        .overlay(Capsule().stroke(TMNFTheme.stroke, lineWidth: 1))
    }
}

/// Button styles: one filled primary action, outlined secondary actions and
/// red destructive actions. All enforce the 44 pt touch target.
struct TMNFButtonStyle: ButtonStyle {
    enum Kind { case primary, secondary, destructive }

    let kind: Kind
    var fullWidth = false

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.subheadline.weight(.semibold))
            .foregroundStyle(foreground)
            .padding(.horizontal, 14)
            .padding(.vertical, 11)
            .frame(minHeight: TMNFTheme.minTap)
            .frame(maxWidth: fullWidth ? .infinity : nil)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(background)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(stroke, lineWidth: 1)
            )
            .opacity(configuration.isPressed ? 0.72 : 1)
    }

    private var foreground: Color {
        switch kind {
        case .primary: return .white
        case .secondary: return TMNFTheme.textPrimary
        case .destructive: return TMNFTheme.danger
        }
    }

    private var background: Color {
        switch kind {
        case .primary: return TMNFTheme.accent
        case .secondary: return TMNFTheme.surface
        case .destructive: return TMNFTheme.danger.opacity(0.14)
        }
    }

    private var stroke: Color {
        switch kind {
        case .primary: return TMNFTheme.accent.opacity(0.9)
        case .secondary: return TMNFTheme.stroke
        case .destructive: return TMNFTheme.danger.opacity(0.35)
        }
    }
}

extension ButtonStyle where Self == TMNFButtonStyle {
    static var tmnfPrimary: TMNFButtonStyle { TMNFButtonStyle(kind: .primary) }
    static var tmnfPrimaryFull: TMNFButtonStyle { TMNFButtonStyle(kind: .primary, fullWidth: true) }
    static var tmnfSecondary: TMNFButtonStyle { TMNFButtonStyle(kind: .secondary) }
    static var tmnfSecondaryFull: TMNFButtonStyle { TMNFButtonStyle(kind: .secondary, fullWidth: true) }
    static var tmnfDestructive: TMNFButtonStyle { TMNFButtonStyle(kind: .destructive) }
    static var tmnfDestructiveFull: TMNFButtonStyle { TMNFButtonStyle(kind: .destructive, fullWidth: true) }
}

/// Simple key/value row for cards in the sheets.
struct TMNFInfoRow: View {
    let title: String
    let value: String

    var body: some View {
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            Text(title)
                .font(.subheadline)
                .foregroundStyle(TMNFTheme.textSecondary)
            Spacer(minLength: 8)
            Text(value)
                .font(.subheadline.monospacedDigit().weight(.medium))
                .foregroundStyle(TMNFTheme.textPrimary)
                .multilineTextAlignment(.trailing)
        }
        .frame(minHeight: 28)
    }
}

/// Card-styled sheet scaffold: dark backdrop, inline title and Done button.
struct TMNFSheetScaffold<Content: View>: View {
    let title: String
    @ViewBuilder var content: Content
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            ZStack {
                TMNFBackdrop()
                TMNFAdaptiveScroll {
                    VStack(alignment: .leading, spacing: TMNFTheme.spacing) {
                        content
                    }
                    .padding(TMNFTheme.pagePadding)
                    .padding(.bottom, 24)
                }
            }
            .navigationTitle(title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbarBackground(.visible, for: .navigationBar)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                        .fontWeight(.semibold)
                }
            }
        }
        .preferredColorScheme(.dark)
    }
}