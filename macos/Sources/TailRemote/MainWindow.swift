import AppKit
import QuartzCore

// MARK: - Appearance & Theme Helpers

enum HubTheme {
    static let windowWidth: CGFloat = 500
    static let initialHeight: CGFloat = 420
    static let minHeight: CGFloat = 400
    static let maxAutoHeight: CGFloat = 620
    static let maxManualHeight: CGFloat = 680
    static let titlebarHeight: CGFloat = 44

    static let successGreen = NSColor(srgbRed: 0.11, green: 0.66, blue: 0.33, alpha: 1.0)
    static let lightWindowBg = NSColor(srgbRed: 250.0 / 255.0, green: 250.0 / 255.0, blue: 252.0 / 255.0, alpha: 1.0)

    static func isDark(_ appearance: NSAppearance) -> Bool {
        appearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
    }

    static func makeLabel(
        _ text: String = "",
        size: CGFloat,
        weight: NSFont.Weight = .regular,
        monospaced: Bool = false,
        color: NSColor = .labelColor,
        singleLine: Bool = true
    ) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = monospaced
            ? NSFont.monospacedSystemFont(ofSize: size, weight: weight)
            : NSFont.systemFont(ofSize: size, weight: weight)
        label.textColor = color
        label.isEditable = false
        label.isSelectable = false
        label.isBezeled = false
        label.drawsBackground = false
        label.translatesAutoresizingMaskIntoConstraints = false
        if singleLine {
            label.maximumNumberOfLines = 1
            label.lineBreakMode = .byTruncatingTail
            label.cell?.usesSingleLineMode = true
        } else {
            label.maximumNumberOfLines = 0
            label.lineBreakMode = .byWordWrapping
            label.cell?.wraps = true
        }
        return label
    }

    static func symbolImage(
        _ name: String,
        size: CGFloat,
        weight: NSFont.Weight = .regular
    ) -> NSImage? {
        let config = NSImage.SymbolConfiguration(pointSize: size, weight: weight)
        return NSImage(systemSymbolName: name, accessibilityDescription: nil)?
            .withSymbolConfiguration(config)
    }

    @MainActor
    static func makeSymbolView(
        _ name: String,
        size: CGFloat,
        weight: NSFont.Weight = .regular,
        tint: NSColor
    ) -> NSImageView {
        let iv = NSImageView()
        iv.translatesAutoresizingMaskIntoConstraints = false
        iv.image = symbolImage(name, size: size, weight: weight)
        iv.contentTintColor = tint
        return iv
    }

    private final class FullWidthStackView: NSStackView {
        private let trackedViews = NSHashTable<NSView>.weakObjects()

        private func pinFullWidth(_ view: NSView) {
            guard view.superview === self else { return }
            NSLayoutConstraint.activate([
                view.leadingAnchor.constraint(equalTo: leadingAnchor),
                view.trailingAnchor.constraint(equalTo: trailingAnchor),
            ])
        }

        override func addArrangedSubview(_ view: NSView) {
            trackedViews.add(view)
            super.addArrangedSubview(view)
            pinFullWidth(view)
        }

        override func insertArrangedSubview(_ view: NSView, at index: Int) {
            trackedViews.add(view)
            super.insertArrangedSubview(view, at: index)
            pinFullWidth(view)
        }

        override func removeArrangedSubview(_ view: NSView) {
            trackedViews.remove(view)
            super.removeArrangedSubview(view)
        }

        override func didAddSubview(_ subview: NSView) {
            super.didAddSubview(subview)
            if trackedViews.contains(subview) {
                pinFullWidth(subview)
            }
        }
    }

    static func makeStack(
        _ views: [NSView] = [],
        orientation: NSUserInterfaceLayoutOrientation,
        alignment: NSLayoutConstraint.Attribute,
        spacing: CGFloat = 0
    ) -> NSStackView {
        if orientation == .vertical && alignment == .width {
            let stack = FullWidthStackView()
            stack.orientation = .vertical
            stack.alignment = .leading
            stack.spacing = spacing
            stack.translatesAutoresizingMaskIntoConstraints = false
            for view in views {
                stack.addArrangedSubview(view)
            }
            return stack
        }
        let stack = NSStackView(views: views)
        stack.orientation = orientation
        stack.alignment = alignment
        stack.spacing = spacing
        stack.translatesAutoresizingMaskIntoConstraints = false
        return stack
    }

    static func makeSpacer(
        minWidth: CGFloat = 0,
        priority: NSLayoutConstraint.Priority = .defaultLow
    ) -> NSView {
        let spacer = NSView()
        spacer.translatesAutoresizingMaskIntoConstraints = false
        spacer.setContentHuggingPriority(priority, for: .horizontal)
        spacer.setContentCompressionResistancePriority(priority, for: .horizontal)
        if minWidth > 0 {
            spacer.widthAnchor.constraint(greaterThanOrEqualToConstant: minWidth).isActive = true
        }
        return spacer
    }

    @MainActor
    static func makeDivider(alpha: CGFloat = 0.45, leadingInset: CGFloat = 0) -> NSView {
        let line = ThemedView(style: .fill(.labelColor, lightAlpha: alpha * 0.16, darkAlpha: alpha * 0.18))
        line.pinSize(height: 1)
        guard leadingInset > 0 else { return line }
        let container = NSView()
        container.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(line)
        line.pinEdges(to: container, leading: leadingInset)
        return container
    }

    @MainActor
    static func makeCard(
        warningBanner: Bool = false,
        cornerRadius: CGFloat = 14,
        hasShadow: Bool = true
    ) -> ThemedView {
        let card = ThemedView(style: warningBanner ? .warningBanner : .card(hasShadow: hasShadow))
        if let layer = card.layer {
            layer.cornerRadius = cornerRadius
            layer.cornerCurve = .continuous
            layer.borderWidth = 1
            layer.masksToBounds = false
            if hasShadow && !warningBanner {
                layer.shadowRadius = 6
                layer.shadowOffset = CGSize(width: 0, height: -2)
                layer.shadowOpacity = 1
            }
        }
        return card
    }

    @MainActor
    static func makeDot(size: CGFloat, color: NSColor) -> ThemedView {
        let dot = ThemedView(style: .fill(color))
        dot.layer?.cornerRadius = size / 2
        dot.pinSize(width: size, height: size)
        return dot
    }
}

extension NSView {
    func pinEdges(
        to other: NSView,
        top: CGFloat = 0,
        leading: CGFloat = 0,
        bottom: CGFloat = 0,
        trailing: CGFloat = 0
    ) {
        NSLayoutConstraint.activate([
            leadingAnchor.constraint(equalTo: other.leadingAnchor, constant: leading),
            trailingAnchor.constraint(equalTo: other.trailingAnchor, constant: -trailing),
            topAnchor.constraint(equalTo: other.topAnchor, constant: top),
            bottomAnchor.constraint(equalTo: other.bottomAnchor, constant: -bottom)
        ])
    }

    func pinEdges(to other: NSView, horizontal: CGFloat, vertical: CGFloat) {
        pinEdges(to: other, top: vertical, leading: horizontal, bottom: vertical, trailing: horizontal)
    }

    func pinEdges(to other: NSView, inset: CGFloat) {
        pinEdges(to: other, top: inset, leading: inset, bottom: inset, trailing: inset)
    }

    func pinSize(width: CGFloat? = nil, height: CGFloat? = nil) {
        if let width {
            widthAnchor.constraint(equalToConstant: width).isActive = true
        }
        if let height {
            heightAnchor.constraint(equalToConstant: height).isActive = true
        }
    }

    func pinCenter(in other: NSView) {
        NSLayoutConstraint.activate([
            centerXAnchor.constraint(equalTo: other.centerXAnchor),
            centerYAnchor.constraint(equalTo: other.centerYAnchor)
        ])
    }
}

// MARK: - Core Reusable AppKit Views

/// Single appearance-reactive NSView covering cards, dividers, dots, pills, flipped containers, and root view.
final class ThemedView: NSView {
    enum Style {
        case none
        case windowBackground
        case fill(NSColor, lightAlpha: CGFloat, darkAlpha: CGFloat)
        case card(hasShadow: Bool)
        case warningBanner
        case footerBar

        static func fill(_ color: NSColor, alpha: CGFloat = 1) -> Style {
            .fill(color, lightAlpha: alpha, darkAlpha: alpha)
        }
    }

    var isFlippedView = false
    var isPill = false
    var onRefreshShortcut: (() -> Void)?
    var style: Style {
        didSet { refreshAppearance() }
    }
    var onAppearance: ((ThemedView, Bool) -> Void)? {
        didSet { refreshAppearance() }
    }

    override var isFlipped: Bool { isFlippedView }

    init(
        frame: NSRect = .zero,
        flipped: Bool = false,
        pill: Bool = false,
        translatesMask: Bool = false,
        style: Style = .none,
        onAppearance: ((ThemedView, Bool) -> Void)? = nil
    ) {
        self.isFlippedView = flipped
        self.isPill = pill
        self.style = style
        self.onAppearance = onAppearance
        super.init(frame: frame)
        wantsLayer = true
        translatesAutoresizingMaskIntoConstraints = translatesMask
        refreshAppearance()
    }

    required convenience init?(coder: NSCoder) { fatalError() }

    override func layout() {
        super.layout()
        if isPill {
            layer?.cornerRadius = bounds.height / 2
        }
    }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        if let onRefreshShortcut,
           event.modifierFlags.intersection(.deviceIndependentFlagsMask) == .command,
           event.charactersIgnoringModifiers?.lowercased() == "r" {
            onRefreshShortcut()
            return true
        }
        return super.performKeyEquivalent(with: event)
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        refreshAppearance()
    }

    func refreshAppearance() {
        if case .none = style, onAppearance == nil { return }
        let dark = HubTheme.isDark(effectiveAppearance)
        effectiveAppearance.performAsCurrentDrawingAppearance {
            if let layer {
                switch style {
                case .none:
                    break
                case .windowBackground:
                    layer.backgroundColor = (dark ? NSColor.windowBackgroundColor : HubTheme.lightWindowBg).cgColor
                case .fill(let color, let lightAlpha, let darkAlpha):
                    let alpha = dark ? darkAlpha : lightAlpha
                    layer.backgroundColor = (alpha < 1 ? color.withAlphaComponent(alpha) : color).cgColor
                case .card(let hasShadow):
                    layer.backgroundColor = (dark ? NSColor.white.withAlphaComponent(0.055) : NSColor.controlBackgroundColor).cgColor
                    layer.borderColor = (dark ? NSColor.white.withAlphaComponent(0.11) : NSColor.labelColor.withAlphaComponent(0.07)).cgColor
                    if hasShadow {
                        layer.shadowColor = NSColor.black.withAlphaComponent(dark ? 0.28 : 0.04).cgColor
                    }
                case .warningBanner:
                    layer.backgroundColor = NSColor.systemOrange.withAlphaComponent(dark ? 0.10 : 0.065).cgColor
                    layer.borderColor = NSColor.systemOrange.withAlphaComponent(0.22).cgColor
                    layer.shadowOpacity = 0
                case .footerBar:
                    layer.backgroundColor = (dark ? NSColor.windowBackgroundColor : HubTheme.lightWindowBg).cgColor
                }
            }
            onAppearance?(self, dark)
        }
    }
}

/// Lightweight custom-drawn NSView for vector indicators (signal bars, progress ring).
final class CustomDrawView: NSView {
    enum Content {
        case signalBars(active: Int, isRelayed: Bool)
        case progressRing(Double)
    }

    var content: Content {
        didSet { needsDisplay = true }
    }

    init(width: CGFloat, height: CGFloat, content: Content) {
        self.content = content
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        pinSize(width: width, height: height)
    }

    required convenience init?(coder: NSCoder) { fatalError() }

    override func draw(_ dirtyRect: NSRect) {
        switch content {
        case .signalBars(let active, let isRelayed):
            let activeColor: NSColor = isRelayed ? .systemOrange : .systemGreen
            let inactiveColor = NSColor.labelColor.withAlphaComponent(0.18)
            for idx in 0..<3 {
                let rect = NSRect(x: CGFloat(idx) * 4.0, y: 0, width: 2.5, height: CGFloat(4 + idx * 3))
                (idx < active ? activeColor : inactiveColor).setFill()
                NSBezierPath(roundedRect: rect, xRadius: 1, yRadius: 1).fill()
            }
        case .progressRing(let progress):
            let center = CGPoint(x: bounds.midX, y: bounds.midY)
            let radius: CGFloat = 6.5

            let track = NSBezierPath()
            track.appendArc(withCenter: center, radius: radius, startAngle: 0, endAngle: 360)
            track.lineWidth = 2
            NSColor.labelColor.withAlphaComponent(0.14).setStroke()
            track.stroke()

            let clamped = CGFloat(min(1.0, max(0.04, progress)))
            let arc = NSBezierPath()
            arc.appendArc(withCenter: center, radius: radius, startAngle: 90, endAngle: 90 - clamped * 360, clockwise: true)
            arc.lineWidth = 2
            arc.lineCapStyle = .round
            NSColor.controlAccentColor.setStroke()
            arc.stroke()
        }
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        needsDisplay = true
    }
}

/// Value-type wrapper combining a themed rounded square and a centered SF Symbol.
@MainActor
struct IconBadge {
    enum Tone {
        case accent, muted, warning, warningStrong, success

        var tint: NSColor {
            switch self {
            case .accent: .controlAccentColor
            case .muted: .secondaryLabelColor
            case .warning, .warningStrong: .systemOrange
            case .success: .systemGreen
            }
        }

        var bgLightAlpha: CGFloat {
            switch self {
            case .accent: 0.12
            case .muted: 0.10
            case .warning, .success: 0.11
            case .warningStrong: 0.14
            }
        }

        var bgDarkAlpha: CGFloat {
            switch self {
            case .accent: 0.12
            case .muted: 0.10
            case .warning, .success: 0.18
            case .warningStrong: 0.22
            }
        }
    }

    let view: ThemedView
    private let imageView = NSImageView()
    private let symbolSize: CGFloat
    private let symbolWeight: NSFont.Weight

    init(
        size: CGFloat,
        cornerRadius: CGFloat,
        symbol: String,
        symbolSize: CGFloat,
        symbolWeight: NSFont.Weight = .medium,
        tone: Tone
    ) {
        self.symbolSize = symbolSize
        self.symbolWeight = symbolWeight
        self.view = ThemedView()
        view.layer?.cornerRadius = cornerRadius
        view.layer?.cornerCurve = .continuous
        view.pinSize(width: size, height: size)

        imageView.translatesAutoresizingMaskIntoConstraints = false
        imageView.imageScaling = .scaleProportionallyDown
        view.addSubview(imageView)
        imageView.pinCenter(in: view)

        configure(symbol: symbol, tone: tone)
    }

    func configure(symbol: String, tone: Tone) {
        imageView.image = HubTheme.symbolImage(symbol, size: symbolSize, weight: symbolWeight)
        imageView.contentTintColor = tone.tint
        view.style = .fill(tone.tint, lightAlpha: tone.bgLightAlpha, darkAlpha: tone.bgDarkAlpha)
    }
}

// MARK: - HubActionControl & ModernButton

/// Accessible, keyboard-focusable control used for all custom clickable controls in the Hub.
class HubActionControl: NSControl, NSAccessibilityButton {
    var onClick: (() -> Void)?
    var customAccessibilityRole: NSAccessibility.Role = .button
    var customAccessibilityLabel: String?
    var customAccessibilityValue: Any?
    var focusRingCornerRadius: CGFloat = 8
    var isPill = false
    var pointingHandCursor = false
    var tracksHover = false
    var hoverFill: (color: NSColor, restAlpha: CGFloat, hoverAlpha: CGFloat)? {
        didSet { refreshAppearance() }
    }
    weak var hoverLabel: NSTextField?
    var onAppearance: ((HubActionControl, Bool, Bool) -> Void)? {
        didSet { refreshAppearance() }
    }

    private(set) var isHovering = false
    private var hoverTrackingArea: NSTrackingArea?

    override var acceptsFirstResponder: Bool { isEnabled }

    override var canBecomeKeyView: Bool {
        isEnabled && !isHiddenOrHasHiddenAncestor
    }

    override var focusRingMaskBounds: NSRect { bounds }

    override func layout() {
        super.layout()
        if isPill {
            let radius = bounds.height / 2
            layer?.cornerRadius = radius
            focusRingCornerRadius = radius
        }
    }

    override func resetCursorRects() {
        if pointingHandCursor {
            addCursorRect(bounds, cursor: .pointingHand)
        }
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        guard tracksHover else { return }
        if let hoverTrackingArea { removeTrackingArea(hoverTrackingArea) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        hoverTrackingArea = area
    }

    override func mouseEntered(with event: NSEvent) {
        guard tracksHover else { return }
        if !isHovering {
            isHovering = true
            refreshAppearance()
        }
    }

    override func mouseExited(with event: NSEvent) {
        guard tracksHover else { return }
        if isHovering {
            isHovering = false
            refreshAppearance()
        }
    }

    override func mouseDown(with event: NSEvent) {
        guard isEnabled else { return }
        performPrimaryAction()
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        refreshAppearance()
    }

    func refreshAppearance() {
        if let hoverLabel {
            hoverLabel.textColor = isHovering ? .labelColor : .secondaryLabelColor
        }
        guard hoverFill != nil || onAppearance != nil else { return }
        let dark = HubTheme.isDark(effectiveAppearance)
        effectiveAppearance.performAsCurrentDrawingAppearance {
            if let hoverFill {
                let alpha = isHovering ? hoverFill.hoverAlpha : hoverFill.restAlpha
                layer?.backgroundColor = (alpha > 0 ? hoverFill.color.withAlphaComponent(alpha) : .clear).cgColor
            }
            onAppearance?(self, dark, isHovering)
        }
    }

    override func drawFocusRingMask() {
        let radius = focusRingCornerRadius > 0 ? focusRingCornerRadius : bounds.height / 2
        NSBezierPath(roundedRect: bounds, xRadius: radius, yRadius: radius).fill()
    }

    func performPrimaryAction() {
        guard isEnabled else { return }
        onClick?()
    }

    override func keyDown(with event: NSEvent) {
        guard isEnabled else {
            super.keyDown(with: event)
            return
        }
        if let chars = event.charactersIgnoringModifiers,
           chars == " " || chars == "\r" || chars == "\u{0003}" {
            performPrimaryAction()
            return
        }
        super.keyDown(with: event)
    }

    override func isAccessibilityElement() -> Bool { true }

    override func accessibilityRole() -> NSAccessibility.Role? {
        customAccessibilityRole
    }

    override func accessibilityLabel() -> String? {
        if let customAccessibilityLabel, !customAccessibilityLabel.isEmpty {
            return customAccessibilityLabel
        }
        if let tip = toolTip, !tip.isEmpty {
            return tip
        }
        return nil
    }

    override func accessibilityValue() -> Any? {
        customAccessibilityValue
    }

    override func accessibilityPerformPress() -> Bool {
        guard isEnabled else { return false }
        performPrimaryAction()
        return true
    }
}

final class ModernButton: HubActionControl {
    enum Variant: Equatable {
        case primary, success, secondary, icon
    }

    var variant: Variant {
        didSet { if variant != oldValue { updateVisuals() } }
    }
    let compact: Bool

    var isLoading: Bool = false {
        didSet { if isLoading != oldValue { updateLoadingState() } }
    }

    override var isEnabled: Bool {
        didSet { updateVisuals() }
    }

    private var pressed = false {
        didSet { if pressed != oldValue { updateVisuals() } }
    }

    private let gradientLayer = CAGradientLayer()
    private let contentStack = NSStackView()
    private let leadingIconView = NSImageView()
    private let titleLabel: NSTextField
    private let trailingIconView = NSImageView()
    private let spinner = NSProgressIndicator()
    private var minWidthConstraint: NSLayoutConstraint?

    init(
        variant: Variant,
        compact: Bool = false,
        minWidth: CGFloat? = nil,
        title: String = "",
        leadingSymbol: String? = nil,
        trailingSymbol: String? = nil,
        onClick: (() -> Void)? = nil
    ) {
        self.variant = variant
        self.compact = compact
        self.titleLabel = HubTheme.makeLabel(
            title,
            size: compact ? 12.5 : 13,
            weight: .semibold,
            color: .white,
            singleLine: true
        )
        super.init(frame: .zero)
        self.onClick = onClick
        self.tracksHover = true
        wantsLayer = true
        translatesAutoresizingMaskIntoConstraints = false

        let radius: CGFloat = compact ? 8 : 9
        focusRingCornerRadius = radius
        layer?.cornerRadius = radius
        layer?.cornerCurve = .continuous
        layer?.borderWidth = 1
        layer?.masksToBounds = false

        gradientLayer.cornerRadius = radius
        gradientLayer.cornerCurve = .continuous
        gradientLayer.startPoint = CGPoint(x: 0.5, y: 1.0)
        gradientLayer.endPoint = CGPoint(x: 0.5, y: 0.0)
        layer?.insertSublayer(gradientLayer, at: 0)

        contentStack.orientation = .horizontal
        contentStack.alignment = .centerY
        contentStack.spacing = trailingSymbol != nil ? 4 : 6
        contentStack.setHuggingPriority(.required, for: .horizontal)
        contentStack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(contentStack)

        for iv in [leadingIconView, trailingIconView] {
            iv.translatesAutoresizingMaskIntoConstraints = false
            iv.imageScaling = .scaleProportionallyDown
            iv.setContentHuggingPriority(.required, for: .horizontal)
        }

        contentStack.addArrangedSubview(leadingIconView)
        contentStack.addArrangedSubview(titleLabel)
        contentStack.addArrangedSubview(trailingIconView)

        spinner.style = .spinning
        spinner.controlSize = .mini
        spinner.translatesAutoresizingMaskIntoConstraints = false
        spinner.isHidden = true
        addSubview(spinner)

        titleLabel.setContentHuggingPriority(.required, for: .horizontal)
        titleLabel.setContentCompressionResistancePriority(.required, for: .horizontal)

        let hPad: CGFloat = variant == .icon ? 0 : (compact ? 11 : 14)
        let height: CGFloat = compact ? 28 : 34
        let hugLeading = contentStack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: hPad)
        hugLeading.priority = NSLayoutConstraint.Priority(999)
        let hugTrailing = contentStack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -hPad)
        hugTrailing.priority = NSLayoutConstraint.Priority(999)
        var constraints: [NSLayoutConstraint] = [
            heightAnchor.constraint(equalToConstant: height),
            contentStack.centerXAnchor.constraint(equalTo: centerXAnchor),
            contentStack.centerYAnchor.constraint(equalTo: centerYAnchor),
            contentStack.leadingAnchor.constraint(greaterThanOrEqualTo: leadingAnchor, constant: hPad),
            contentStack.trailingAnchor.constraint(lessThanOrEqualTo: trailingAnchor, constant: -hPad),
            hugLeading,
            hugTrailing,
            spinner.centerXAnchor.constraint(equalTo: centerXAnchor),
            spinner.centerYAnchor.constraint(equalTo: centerYAnchor)
        ]
        if let mw = minWidth ?? (variant == .icon ? 36 : nil) {
            let c = widthAnchor.constraint(greaterThanOrEqualToConstant: mw)
            minWidthConstraint = c
            constraints.append(c)
        }
        NSLayoutConstraint.activate(constraints)

        setContentHuggingPriority(.required, for: .horizontal)
        setContentCompressionResistancePriority(.required, for: .horizontal)

        configure(title: title, leadingSymbol: leadingSymbol, trailingSymbol: trailingSymbol)
        updateVisuals()
    }

    required convenience init?(coder: NSCoder) { fatalError() }

    func setStableWidth(forTitles titles: [String], leadingSymbols: [String] = [], minWidth: CGFloat = 0) {
        let font = titleLabel.font ?? NSFont.systemFont(ofSize: compact ? 12.5 : 13, weight: .semibold)
        let maxTextWidth = titles
            .map { ceil(($0 as NSString).size(withAttributes: [.font: font]).width) }
            .max() ?? 0
        let maxIconWidth = leadingSymbols
            .compactMap { HubTheme.symbolImage($0, size: compact ? 12.5 : 13, weight: .semibold)?.size.width }
            .max() ?? 0
        let hPad: CGFloat = variant == .icon ? 0 : (compact ? 11 : 14)
        let iconPart: CGFloat = maxIconWidth > 0 ? ceil(maxIconWidth) + contentStack.spacing : 0
        let target = max(minWidth, maxTextWidth + iconPart + hPad * 2 + 2)
        if let minWidthConstraint {
            minWidthConstraint.constant = target
        } else {
            let c = widthAnchor.constraint(greaterThanOrEqualToConstant: target)
            c.isActive = true
            minWidthConstraint = c
        }
    }

    func configure(
        title: String,
        leadingSymbol: String? = nil,
        trailingSymbol: String? = nil
    ) {
        titleLabel.stringValue = title
        titleLabel.isHidden = title.isEmpty

        if let leadingSymbol {
            leadingIconView.image = HubTheme.symbolImage(leadingSymbol, size: compact ? 12.5 : 13, weight: .semibold)
            leadingIconView.isHidden = false
        } else {
            leadingIconView.isHidden = true
        }

        if let trailingSymbol {
            trailingIconView.image = HubTheme.symbolImage(trailingSymbol, size: 10, weight: .bold)
            trailingIconView.isHidden = false
        } else {
            trailingIconView.isHidden = true
        }
        updateVisuals()
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        gradientLayer.frame = bounds
        CATransaction.commit()
    }

    override func accessibilityLabel() -> String? {
        if let customAccessibilityLabel, !customAccessibilityLabel.isEmpty {
            return customAccessibilityLabel
        }
        if !titleLabel.stringValue.isEmpty {
            return titleLabel.stringValue
        }
        return super.accessibilityLabel()
    }

    override func mouseDown(with event: NSEvent) {
        guard isEnabled else { return }
        pressed = true
        guard let window else { return }
        while let next = window.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
            let inside = bounds.contains(convert(next.locationInWindow, from: nil))
            if next.type == .leftMouseUp {
                pressed = false
                if inside && isEnabled { performPrimaryAction() }
                break
            } else {
                pressed = inside
            }
        }
    }

    override func refreshAppearance() {
        if !isHovering { pressed = false }
        updateVisuals()
    }

    private func updateLoadingState() {
        contentStack.isHidden = isLoading
        spinner.isHidden = !isLoading
        if isLoading { spinner.startAnimation(nil) } else { spinner.stopAnimation(nil) }
        updateVisuals()
    }

    private func updateVisuals() {
        let dark = HubTheme.isDark(effectiveAppearance)
        let tinted = variant == .primary || variant == .success
        let hovering = isHovering
        effectiveAppearance.performAsCurrentDrawingAppearance {
            guard let layer else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)

            let fgColor: NSColor = tinted ? .white : .labelColor
            titleLabel.textColor = fgColor
            leadingIconView.contentTintColor = fgColor
            trailingIconView.contentTintColor = fgColor

            if !isEnabled && tinted {
                let muted = dark
                    ? NSColor.white.withAlphaComponent(0.28)
                    : NSColor.labelColor.withAlphaComponent(0.22)
                gradientLayer.isHidden = true
                layer.backgroundColor = muted.cgColor
                layer.borderColor = NSColor.white.withAlphaComponent(0.14).cgColor
                layer.shadowOpacity = 0
                alphaValue = 1.0
            } else if tinted {
                let tint = variant == .success ? HubTheme.successGreen : NSColor.controlAccentColor
                let topAlpha: CGFloat = pressed ? 0.85 : (hovering ? 0.96 : 1.0)
                let botAlpha: CGFloat = pressed ? 0.78 : (hovering ? 0.86 : 0.90)
                gradientLayer.isHidden = false
                gradientLayer.colors = [
                    tint.withAlphaComponent(topAlpha).cgColor,
                    tint.withAlphaComponent(botAlpha).cgColor
                ]
                layer.backgroundColor = NSColor.clear.cgColor
                layer.borderColor = NSColor.white.withAlphaComponent(0.18).cgColor
                layer.shadowColor = tint.withAlphaComponent(hovering ? 0.28 : 0.18).cgColor
                layer.shadowRadius = compact ? 4 : 6
                layer.shadowOffset = CGSize(width: 0, height: -1)
                layer.shadowOpacity = 1
                alphaValue = 1.0
            } else {
                gradientLayer.isHidden = true
                if dark {
                    let a: CGFloat = pressed ? 0.14 : (hovering ? 0.11 : 0.08)
                    layer.backgroundColor = NSColor.white.withAlphaComponent(a).cgColor
                    layer.borderColor = NSColor.white.withAlphaComponent(hovering ? 0.22 : 0.14).cgColor
                } else {
                    let base = NSColor.controlBackgroundColor
                    let overlayAlpha: CGFloat = pressed ? 0.09 : (hovering ? 0.05 : 0)
                    let blended = overlayAlpha > 0
                        ? (base.blended(withFraction: overlayAlpha, of: .labelColor) ?? base)
                        : base
                    layer.backgroundColor = blended.cgColor
                    layer.borderColor = NSColor.labelColor.withAlphaComponent(hovering ? 0.16 : 0.10).cgColor
                }
                layer.shadowColor = NSColor.black.withAlphaComponent(0.04).cgColor
                layer.shadowRadius = 2
                layer.shadowOffset = CGSize(width: 0, height: -1)
                layer.shadowOpacity = 1
                alphaValue = isEnabled ? 1.0 : 0.45
            }

            CATransaction.commit()
        }
    }
}

// MARK: - Vector Indicator Helpers

private func signalBarCount(isRelayed: Bool, latencyMs: Int?) -> Int {
    if let ms = latencyMs {
        return ms < 60 ? 3 : (ms < 150 ? 2 : 1)
    }
    return isRelayed ? 2 : 3
}

@MainActor
private func makeSignalBarsView(isRelayed: Bool, latencyMs: Int?) -> CustomDrawView {
    CustomDrawView(
        width: 10.5,
        height: 10,
        content: .signalBars(active: signalBarCount(isRelayed: isRelayed, latencyMs: latencyMs), isRelayed: isRelayed)
    )
}

// MARK: - Pure-Swift Composite Hub Components

@MainActor
private struct ShareTabButton {
    let control = HubActionControl()
    private let dot = HubTheme.makeDot(size: 6, color: .systemGreen)
    private let label: NSTextField

    init(title: String, onSelect: @escaping () -> Void) {
        self.label = HubTheme.makeLabel(title, size: 11.5, weight: .medium, color: .secondaryLabelColor)
        control.wantsLayer = true
        control.translatesAutoresizingMaskIntoConstraints = false
        control.customAccessibilityRole = .radioButton
        control.customAccessibilityLabel = title
        control.customAccessibilityValue = 0
        control.focusRingCornerRadius = 6
        control.layer?.cornerRadius = 6
        control.layer?.cornerCurve = .continuous
        control.onClick = onSelect

        let stack = HubTheme.makeStack([dot, label], orientation: .horizontal, alignment: .centerY, spacing: 5)
        control.addSubview(stack)
        stack.pinEdges(to: control, horizontal: 9, vertical: 4)

        control.onAppearance = { ctrl, dark, _ in
            guard let layer = ctrl.layer else { return }
            if (ctrl.customAccessibilityValue as? Int) == 1 {
                layer.backgroundColor = (dark ? NSColor.white.withAlphaComponent(0.14) : NSColor.controlBackgroundColor).cgColor
                layer.borderWidth = dark ? 0.75 : 0
                layer.borderColor = (dark ? NSColor.white.withAlphaComponent(0.10) : NSColor.clear).cgColor
                layer.shadowColor = NSColor.black.withAlphaComponent(dark ? 0.25 : 0.08).cgColor
                layer.shadowRadius = 1.5
                layer.shadowOffset = CGSize(width: 0, height: -0.5)
                layer.shadowOpacity = 1
            } else {
                layer.backgroundColor = NSColor.clear.cgColor
                layer.borderWidth = 0
                layer.shadowOpacity = 0
            }
        }
    }

    func update(selected: Bool, active: Bool) {
        control.customAccessibilityValue = selected ? 1 : 0
        label.font = NSFont.systemFont(ofSize: 11.5, weight: selected ? .semibold : .medium)
        label.textColor = selected ? .labelColor : .secondaryLabelColor
        dot.style = .fill(active ? .systemGreen : NSColor.secondaryLabelColor.withAlphaComponent(0.35))
        control.refreshAppearance()
    }
}

@MainActor
private struct PermissionRow {
    let view = NSView()
    private let iconName: String
    private let badge: IconBadge
    private let titleLabel = HubTheme.makeLabel("", size: 13, weight: .semibold)
    private let subtitleLabel = HubTheme.makeLabel("", size: 11.5, color: .secondaryLabelColor)
    private let grantedStack: NSStackView
    private let grantedText = HubTheme.makeLabel("", size: 12, weight: .medium, color: .systemGreen)
    private let grantButton = ModernButton(variant: .primary, compact: true, title: AppLanguage.shared.t("perm.grant"))

    init(icon: String, onGrant: @escaping () -> Void) {
        self.iconName = icon
        self.badge = IconBadge(
            size: 28,
            cornerRadius: 8,
            symbol: icon,
            symbolSize: 12.5,
            symbolWeight: .semibold,
            tone: .warning
        )

        let grantedIcon = HubTheme.makeSymbolView("checkmark.circle.fill", size: 12, tint: .systemGreen)
        self.grantedStack = HubTheme.makeStack([grantedIcon, grantedText], orientation: .horizontal, alignment: .centerY, spacing: 4)
        grantedStack.edgeInsets = NSEdgeInsets(top: 0, left: 6, bottom: 0, right: 6)

        view.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        subtitleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        grantButton.onClick = onGrant

        let textStack = HubTheme.makeStack([titleLabel, subtitleLabel], orientation: .vertical, alignment: .leading, spacing: 1.5)
        let spacer = HubTheme.makeSpacer(minWidth: 8, priority: .init(1))
        let row = HubTheme.makeStack([badge.view, textStack, spacer, grantedStack, grantButton], orientation: .horizontal, alignment: .centerY, spacing: 11)
        view.addSubview(row)
        row.pinEdges(to: view, horizontal: 11, vertical: 9)
    }

    func update(title: String, subtitle: String, granted: Bool, primaryCTA: Bool, grantedLabel: String, grantLabel: String) {
        badge.configure(symbol: granted ? "checkmark" : iconName, tone: granted ? .success : .warning)
        titleLabel.stringValue = title
        titleLabel.textColor = granted ? .secondaryLabelColor : .labelColor
        subtitleLabel.stringValue = subtitle
        grantedText.stringValue = grantedLabel
        grantButton.variant = primaryCTA ? .primary : .secondary
        grantButton.configure(title: grantLabel)
        grantedStack.isHidden = !granted
        grantButton.isHidden = granted
    }
}

@MainActor
private struct PermissionsBanner {
    let view = HubTheme.makeCard(warningBanner: true, cornerRadius: 14, hasShadow: false)
    private let headerTitle = HubTheme.makeLabel("", size: 13.5, weight: .semibold)
    private let screenRow: PermissionRow
    private let accessRow: PermissionRow

    init(onRequestPermission: @escaping (String) -> Void) {
        let headerBadge = IconBadge(
            size: 22,
            cornerRadius: 6.5,
            symbol: "hand.raised.fill",
            symbolSize: 11,
            symbolWeight: .semibold,
            tone: .warningStrong
        )
        self.screenRow = PermissionRow(icon: "record.circle") { onRequestPermission("screen") }
        self.accessRow = PermissionRow(icon: "cursorarrow.click.2") { onRequestPermission("control") }

        let headerRow = HubTheme.makeStack([headerBadge.view, headerTitle], orientation: .horizontal, alignment: .centerY, spacing: 8)
        let innerCard = HubTheme.makeCard(cornerRadius: 11, hasShadow: false)
        let rowsStack = HubTheme.makeStack([screenRow.view, HubTheme.makeDivider(alpha: 0.45, leadingInset: 48), accessRow.view], orientation: .vertical, alignment: .width)
        innerCard.addSubview(rowsStack)
        rowsStack.pinEdges(to: innerCard)

        let mainStack = HubTheme.makeStack([headerRow, innerCard], orientation: .vertical, alignment: .width, spacing: 11)
        view.addSubview(mainStack)
        mainStack.pinEdges(to: view, inset: 14)
    }

    func update(model: HubViewModel) {
        let lang = AppLanguage.shared
        headerTitle.stringValue = lang.t("perm.title")
        screenRow.update(
            title: lang.t("perm.screenName"),
            subtitle: lang.t("perm.screenDesc"),
            granted: model.screenRecording,
            primaryCTA: !model.screenRecording,
            grantedLabel: lang.t("perm.granted"),
            grantLabel: lang.t("perm.grant")
        )
        accessRow.update(
            title: lang.t("perm.accessibilityName"),
            subtitle: lang.t("perm.accessibilityDesc"),
            granted: model.accessibility,
            primaryCTA: model.screenRecording && !model.accessibility,
            grantedLabel: lang.t("perm.granted"),
            grantLabel: lang.t("perm.grant")
        )
    }
}

@MainActor
private final class PeerRow {
    let view = NSView()
    private var currentPeer: DesktopPeer
    private let onConnect: (DesktopPeer) -> Void

    private let badge: IconBadge
    private let nameLabel: NSTextField

    private let statusDot: ThemedView
    private let nameButton = HubActionControl()
    private let statusLabel = HubTheme.makeLabel("", size: 12, color: .secondaryLabelColor)
    private let statusSubtitleStack: NSStackView
    private var copiedURL = false
    private var copiedResetTask: Task<Void, Never>?
    private var lastIncoming = false
    private var lastIsConnecting = false
    private var lastStableWidthLang: String?

    private let relayBars: CustomDrawView
    private let relayLabel = HubTheme.makeLabel("DERP", size: 12, color: .systemOrange)
    private let relaySubtitleButton = HubActionControl()

    private let directBars: CustomDrawView
    private let directLabel = HubTheme.makeLabel("", size: 12, color: .secondaryLabelColor)
    private let directSubtitleStack: NSStackView

    private let connectButton: ModernButton
    private let offlinePill: ThemedView
    private let offlineLabel = HubTheme.makeLabel(AppLanguage.shared.t("devices.offline"), size: 12, weight: .medium, color: .tertiaryLabelColor)

    init(
        peer: DesktopPeer,
        incoming: Bool,
        isConnecting: Bool,
        onConnect: @escaping (DesktopPeer) -> Void,
        onOpenTroubleshooting: @escaping () -> Void
    ) {
        self.currentPeer = peer
        self.onConnect = onConnect

        self.badge = IconBadge(
            size: 34,
            cornerRadius: 9,
            symbol: "laptopcomputer",
            symbolSize: 15,
            symbolWeight: .medium,
            tone: peer.available ? .accent : .muted
        )
        self.nameLabel = HubTheme.makeLabel(peer.name, size: 14, weight: .semibold)
        self.statusDot = HubTheme.makeDot(size: 6, color: .systemBlue)
        self.statusSubtitleStack = HubTheme.makeStack([statusDot, statusLabel], orientation: .horizontal, alignment: .centerY, spacing: 5)

        self.relayBars = makeSignalBarsView(isRelayed: true, latencyMs: peer.latencyMs)
        let qIcon = HubTheme.makeSymbolView("questionmark.circle", size: 11, weight: .medium, tint: NSColor.systemOrange.withAlphaComponent(0.85))
        relaySubtitleButton.translatesAutoresizingMaskIntoConstraints = false
        relaySubtitleButton.focusRingCornerRadius = 4
        relaySubtitleButton.pointingHandCursor = true
        relaySubtitleButton.onClick = onOpenTroubleshooting
        let relayStack = HubTheme.makeStack([relayBars, relayLabel, qIcon], orientation: .horizontal, alignment: .centerY, spacing: 5)
        relaySubtitleButton.addSubview(relayStack)
        relayStack.pinEdges(to: relaySubtitleButton)

        self.directBars = makeSignalBarsView(isRelayed: false, latencyMs: peer.latencyMs)
        self.directSubtitleStack = HubTheme.makeStack([directBars, directLabel], orientation: .horizontal, alignment: .centerY, spacing: 5)

        self.connectButton = ModernButton(
            variant: .primary,
            compact: true,
            minWidth: 86,
            title: AppLanguage.shared.t("devices.connect"),
            trailingSymbol: "arrow.up.right"
        )
        self.offlinePill = ThemedView(pill: true, style: .fill(.labelColor, alpha: 0.04))
        offlinePill.addSubview(offlineLabel)
        offlineLabel.pinEdges(to: offlinePill, horizontal: 9, vertical: 5)

        view.translatesAutoresizingMaskIntoConstraints = false
        nameLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        nameButton.translatesAutoresizingMaskIntoConstraints = false
        nameButton.focusRingCornerRadius = 4
        nameButton.addSubview(nameLabel)
        nameLabel.pinEdges(to: nameButton)
        nameButton.onClick = { [weak self] in
            guard let self, let url = self.currentPeer.url else { return }
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(url.absoluteString, forType: .string)
            self.copiedURL = true
            self.update(peer: self.currentPeer, incoming: self.lastIncoming, isConnecting: self.lastIsConnecting, lang: AppLanguage.shared)
            self.copiedResetTask?.cancel()
            self.copiedResetTask = Task { @MainActor [weak self] in
                try? await Task.sleep(nanoseconds: 1_500_000_000)
                guard !Task.isCancelled, let self else { return }
                self.copiedURL = false
                self.update(peer: self.currentPeer, incoming: self.lastIncoming, isConnecting: self.lastIsConnecting, lang: AppLanguage.shared)
            }
        }
        connectButton.onClick = { [weak self] in
            guard let self else { return }
            self.onConnect(self.currentPeer)
        }

        let textStack = HubTheme.makeStack([
            nameButton,
            statusSubtitleStack,
            relaySubtitleButton,
            directSubtitleStack
        ], orientation: .vertical, alignment: .leading, spacing: 2)

        let spacer = HubTheme.makeSpacer(priority: .init(1))
        let row = HubTheme.makeStack([badge.view, textStack, spacer, connectButton, offlinePill], orientation: .horizontal, alignment: .centerY, spacing: 12)
        view.addSubview(row)
        row.pinEdges(to: view, horizontal: 14, vertical: 10)

        update(peer: peer, incoming: incoming, isConnecting: isConnecting, lang: AppLanguage.shared)
    }

    func update(peer: DesktopPeer, incoming: Bool, isConnecting: Bool, lang: AppLanguage) {
        currentPeer = peer
        lastIncoming = incoming
        lastIsConnecting = isConnecting

        let isViewing = peer.available && peer.viewing && !incoming
        let isRelayed = peer.networkPath?.hasPrefix("relay:") == true
        let relayRegion = isRelayed
            ? String(peer.networkPath!.dropFirst(6)).trimmingCharacters(in: .whitespacesAndNewlines)
            : ""
        let relayTag = relayRegion.isEmpty ? "DERP" : "DERP (\(relayRegion))"
        let baseSubtitle: String
        if incoming {
            baseSubtitle = lang.t("devices.controlling")
        } else if !peer.available {
            baseSubtitle = lang.t("devices.offline")
        } else if isViewing {
            if let ms = peer.latencyMs {
                baseSubtitle = "\(lang.t("devices.connected")) · \(ms) ms"
            } else {
                baseSubtitle = lang.t("devices.connected")
            }
        } else if let ms = peer.latencyMs {
            baseSubtitle = "\(ms) ms"
        } else {
            baseSubtitle = isRelayed ? "" : lang.t("devices.online")
        }
        let relayText = baseSubtitle.isEmpty ? relayTag : "\(baseSubtitle) · \(relayTag)"

        badge.configure(
            symbol: peer.deviceType == "desktop" ? "desktopcomputer" : "laptopcomputer",
            tone: peer.available ? .accent : .muted
        )
        nameLabel.stringValue = peer.name
        nameButton.isEnabled = peer.url != nil
        nameButton.pointingHandCursor = peer.url != nil
        nameButton.toolTip = peer.url?.absoluteString
        nameButton.customAccessibilityLabel = peer.name

        if copiedURL {
            statusDot.style = .fill(HubTheme.successGreen)
            statusLabel.textColor = HubTheme.successGreen
            statusLabel.stringValue = lang.t("share.copied")
            statusSubtitleStack.isHidden = false
            relaySubtitleButton.isHidden = true
            directSubtitleStack.isHidden = true
        } else if incoming || !peer.available {
            statusDot.style = .fill(incoming ? .systemBlue : NSColor.secondaryLabelColor.withAlphaComponent(0.45))
            statusLabel.textColor = .secondaryLabelColor
            statusLabel.stringValue = baseSubtitle
            statusSubtitleStack.isHidden = false
            relaySubtitleButton.isHidden = true
            directSubtitleStack.isHidden = true
        } else if isRelayed {
            relayBars.content = .signalBars(active: signalBarCount(isRelayed: true, latencyMs: peer.latencyMs), isRelayed: true)
            relayLabel.stringValue = relayText
            relaySubtitleButton.customAccessibilityLabel = relayText
            statusSubtitleStack.isHidden = true
            relaySubtitleButton.isHidden = false
            directSubtitleStack.isHidden = true
        } else {
            directBars.content = .signalBars(active: signalBarCount(isRelayed: false, latencyMs: peer.latencyMs), isRelayed: false)
            directLabel.textColor = isViewing ? HubTheme.successGreen : .secondaryLabelColor
            directLabel.stringValue = baseSubtitle
            statusSubtitleStack.isHidden = true
            relaySubtitleButton.isHidden = true
            directSubtitleStack.isHidden = false
        }

        connectButton.isHidden = !peer.available
        offlinePill.isHidden = peer.available
        if peer.available {
            if lastStableWidthLang != lang.resolvedCode {
                lastStableWidthLang = lang.resolvedCode
                connectButton.setStableWidth(
                    forTitles: [lang.t("devices.connect"), lang.t("devices.show")],
                    minWidth: 86
                )
            }
            connectButton.variant = isViewing ? .secondary : .primary
            connectButton.configure(
                title: lang.t(isViewing ? "devices.show" : "devices.connect")
            )
            connectButton.isLoading = isConnecting
            connectButton.isEnabled = !isConnecting
        } else {
            offlineLabel.stringValue = lang.t("devices.offline")
        }
    }
}

// MARK: - HubViewController

@MainActor
final class HubViewController: NSViewController {
    let model: HubViewModel
    private let onDesiredHeight: ((CGFloat) -> Void)?

    private let rootView = ThemedView(
        frame: NSRect(x: 0, y: 0, width: HubTheme.windowWidth, height: HubTheme.initialHeight),
        translatesMask: true,
        style: .windowBackground
    )

    // Titlebar controls
    private let titlebarTabsContainer = ThemedView(style: .fill(.labelColor, alpha: 0.06))
    private var tailscaleTabBtn: ShareTabButton!
    private var directTabBtn: ShareTabButton!
    private let langButton = HubActionControl()
    private let statusPill = ThemedView(pill: true)
    private let statusDot = HubTheme.makeDot(size: 7, color: .systemGreen)
    private let statusLabel = HubTheme.makeLabel("", size: 12, weight: .semibold)

    // Scroll & body
    private let scrollView = NSScrollView()
    private let documentView = ThemedView(flipped: true)
    private let bodyStack = HubTheme.makeStack(orientation: .vertical, alignment: .width, spacing: 18)

    // Share section
    private let shareTitleLabel = HubTheme.makeLabel("", size: 12, weight: .semibold, color: .secondaryLabelColor)
    private var permissionsBanner: PermissionsBanner!
    private let shareCard = HubTheme.makeCard(cornerRadius: 14, hasShadow: true)
    private let tailscaleCard = TailscaleShareCard()
    private let directCard = DirectShareCard()

    // Devices section
    private let devicesTitleLabel = HubTheme.makeLabel("", size: 12, weight: .semibold, color: .secondaryLabelColor)
    private let devicesSpinner = NSProgressIndicator()
    private let emptyCard = HubTheme.makeCard(cornerRadius: 14, hasShadow: false)
    private let emptyIconView = NSImageView()
    private let emptyTitleLabel = HubTheme.makeLabel("", size: 14, weight: .semibold, singleLine: true)
    private let emptySubtitleLabel = HubTheme.makeLabel("", size: 12.5, color: .secondaryLabelColor, singleLine: false)
    private let emptyAICopyButton = ModernButton(variant: .secondary, compact: true, title: AppLanguage.shared.t("ai.copy"))
    private var emptyAICopied = false
    private var emptyAIResetTask: Task<Void, Never>?
    private let peersCard = HubTheme.makeCard(cornerRadius: 14, hasShadow: true)
    private let peersStack = HubTheme.makeStack(orientation: .vertical, alignment: .width, spacing: 0)

    // Footer
    private let footerBar = ThemedView(style: .footerBar)
    private let footerUpdateBox = NSView()
    private var currentFooterUpdateView: NSView?
    private let displayErrorLabel = HubTheme.makeLabel("", size: 12, color: .systemRed)
    private let remoteUnlockCheckbox = NSButton(checkboxWithTitle: "", target: nil, action: nil)
    private let launchAtLoginCheckbox = NSButton(checkboxWithTitle: "", target: nil, action: nil)

    private var observers: [NSObjectProtocol] = []
    private var peerRowsByID: [String: PeerRow] = [:]
    private var renderedPeerIDs: [String] = []

    init(model: HubViewModel, onDesiredHeight: ((CGFloat) -> Void)? = nil) {
        self.model = model
        self.onDesiredHeight = onDesiredHeight
        super.init(nibName: nil, bundle: nil)
    }

    required convenience init?(coder: NSCoder) { fatalError() }

    deinit {
        for observer in observers {
            NotificationCenter.default.removeObserver(observer)
        }
    }

    override func loadView() {
        self.view = rootView
    }

    override func viewDidLoad() {
        super.viewDidLoad()
        buildHierarchy()
        bindCallbacks()
        applyState()
    }

    private func buildHierarchy() {
        rootView.onRefreshShortcut = { [weak self] in
            guard let self else { return }
            Task { await self.model.refreshPeers() }
        }

        // 1. Titlebar (44 pt total: 8 pt top padding + 36 pt bar)
        let titlebarContainer = NSView()
        titlebarContainer.translatesAutoresizingMaskIntoConstraints = false
        let titlebarBar = NSView()
        titlebarBar.translatesAutoresizingMaskIntoConstraints = false
        titlebarContainer.addSubview(titlebarBar)
        rootView.addSubview(titlebarContainer)

        tailscaleTabBtn = ShareTabButton(title: "Tailscale") { [weak self] in self?.model.shareTab = .tailscale }
        directTabBtn = ShareTabButton(title: "LAN / VPN") { [weak self] in self?.model.shareTab = .direct }
        titlebarTabsContainer.layer?.cornerRadius = 8
        titlebarTabsContainer.layer?.cornerCurve = .continuous
        let tabsStack = HubTheme.makeStack([tailscaleTabBtn.control, directTabBtn.control], orientation: .horizontal, alignment: .centerY, spacing: 2)
        titlebarTabsContainer.addSubview(tabsStack)
        tabsStack.pinEdges(to: titlebarTabsContainer, inset: 2)

        // Language menu button (clean icon at rest, subtle hover circle matching Windows)
        langButton.wantsLayer = true
        langButton.translatesAutoresizingMaskIntoConstraints = false
        langButton.tracksHover = true
        langButton.customAccessibilityRole = .popUpButton
        langButton.customAccessibilityLabel = AppLanguage.shared.t("lang.tooltip")
        langButton.focusRingCornerRadius = 12
        langButton.layer?.cornerRadius = 12
        langButton.layer?.cornerCurve = .continuous
        let globeIcon = HubTheme.makeSymbolView("globe", size: 13.5, tint: .secondaryLabelColor)
        langButton.addSubview(globeIcon)
        langButton.pinSize(width: 24, height: 24)
        globeIcon.pinCenter(in: langButton)
        langButton.onAppearance = { ctrl, _, hovered in
            ctrl.layer?.backgroundColor = hovered
                ? NSColor.labelColor.withAlphaComponent(0.06).cgColor
                : NSColor.clear.cgColor
            globeIcon.contentTintColor = hovered ? .labelColor : .secondaryLabelColor
        }
        langButton.onClick = { [weak self] in self?.showLanguageMenu() }

        // Status pill
        let statusStack = HubTheme.makeStack([statusDot, statusLabel], orientation: .horizontal, alignment: .centerY, spacing: 6)
        statusPill.addSubview(statusStack)
        statusStack.pinEdges(to: statusPill, horizontal: 10, vertical: 5)

        let titlebarRight = HubTheme.makeStack([statusPill, langButton], orientation: .horizontal, alignment: .centerY, spacing: 6)
        titlebarBar.addSubview(titlebarTabsContainer)
        titlebarBar.addSubview(titlebarRight)

        NSLayoutConstraint.activate([
            titlebarContainer.topAnchor.constraint(equalTo: rootView.topAnchor),
            titlebarContainer.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            titlebarContainer.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            titlebarContainer.heightAnchor.constraint(equalToConstant: HubTheme.titlebarHeight),

            titlebarBar.topAnchor.constraint(equalTo: titlebarContainer.topAnchor, constant: 6),
            titlebarBar.leadingAnchor.constraint(equalTo: titlebarContainer.leadingAnchor),
            titlebarBar.trailingAnchor.constraint(equalTo: titlebarContainer.trailingAnchor),
            titlebarBar.heightAnchor.constraint(equalToConstant: 36),

            titlebarTabsContainer.centerXAnchor.constraint(equalTo: titlebarBar.centerXAnchor),
            titlebarTabsContainer.centerYAnchor.constraint(equalTo: titlebarBar.centerYAnchor),

            titlebarRight.trailingAnchor.constraint(equalTo: titlebarBar.trailingAnchor, constant: -13),
            titlebarRight.centerYAnchor.constraint(equalTo: titlebarBar.centerYAnchor)
        ])

        // 2. ScrollView & Body
        scrollView.translatesAutoresizingMaskIntoConstraints = false
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = true
        scrollView.hasHorizontalScroller = false
        scrollView.autohidesScrollers = true
        scrollView.borderType = .noBorder
        scrollView.scrollerStyle = .overlay
        rootView.addSubview(scrollView)

        scrollView.documentView = documentView
        documentView.addSubview(bodyStack)
        documentView.widthAnchor.constraint(equalTo: scrollView.contentView.widthAnchor).isActive = true
        bodyStack.pinEdges(to: documentView, top: 10, leading: 18, bottom: 18, trailing: 18)

        // Share section
        permissionsBanner = PermissionsBanner { [weak self] kind in self?.model.requestPermission(kind) }
        let shareCardContent = HubTheme.makeStack([tailscaleCard.view, directCard.view], orientation: .vertical, alignment: .width, spacing: 0)
        shareCard.addSubview(shareCardContent)
        shareCardContent.pinEdges(to: shareCard, inset: 14)

        let shareSection = HubTheme.makeStack([shareTitleLabel, permissionsBanner.view, shareCard], orientation: .vertical, alignment: .width, spacing: 9)
        bodyStack.addArrangedSubview(shareSection)

        // Devices section
        devicesSpinner.style = .spinning
        devicesSpinner.controlSize = .mini
        devicesSpinner.translatesAutoresizingMaskIntoConstraints = false
        devicesSpinner.isHidden = true
        devicesTitleLabel.setContentHuggingPriority(.required, for: .horizontal)

        let devicesHeader = HubTheme.makeStack([devicesTitleLabel, devicesSpinner, HubTheme.makeSpacer(priority: .init(1))], orientation: .horizontal, alignment: .centerY, spacing: 6)

        emptyIconView.translatesAutoresizingMaskIntoConstraints = false
        emptyIconView.contentTintColor = .secondaryLabelColor
        emptyIconView.setContentHuggingPriority(.required, for: .horizontal)
        emptyIconView.setContentCompressionResistancePriority(.required, for: .horizontal)
        emptySubtitleLabel.preferredMaxLayoutWidth = 380
        emptyAICopyButton.isHidden = true
        emptyAICopyButton.onClick = { [weak self] in self?.copyDiscoveryErrorForAI() }
        let emptyTextStack = HubTheme.makeStack([emptyTitleLabel, emptySubtitleLabel, emptyAICopyButton], orientation: .vertical, alignment: .leading, spacing: 6)
        let emptyRow = HubTheme.makeStack([emptyIconView, emptyTextStack], orientation: .horizontal, alignment: .centerY, spacing: 14)
        emptyCard.addSubview(emptyRow)
        emptyRow.pinEdges(to: emptyCard, inset: 16)

        peersCard.addSubview(peersStack)
        peersStack.pinEdges(to: peersCard)

        let devicesSection = HubTheme.makeStack([devicesHeader, emptyCard, peersCard], orientation: .vertical, alignment: .width, spacing: 9)
        bodyStack.addArrangedSubview(devicesSection)

        // 3. Footer Divider & Footer Bar
        let footerDivider = HubTheme.makeDivider(alpha: 0.5)
        rootView.addSubview(footerDivider)
        rootView.addSubview(footerBar)

        footerUpdateBox.translatesAutoresizingMaskIntoConstraints = false
        footerUpdateBox.setContentHuggingPriority(.required, for: .horizontal)
        footerUpdateBox.setContentCompressionResistancePriority(.required, for: .horizontal)
        footerUpdateBox.pinSize(height: 24)

        displayErrorLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        for (cb, action) in [(remoteUnlockCheckbox, #selector(toggleRemoteUnlock(_:))), (launchAtLoginCheckbox, #selector(toggleLaunchAtLogin(_:)))] {
            cb.target = self
            cb.action = action
            cb.translatesAutoresizingMaskIntoConstraints = false
            cb.setContentHuggingPriority(.required, for: .horizontal)
        }

        let footerStack = HubTheme.makeStack([
            footerUpdateBox,
            displayErrorLabel,
            HubTheme.makeSpacer(),
            remoteUnlockCheckbox,
            launchAtLoginCheckbox
        ], orientation: .horizontal, alignment: .centerY, spacing: 12)
        footerBar.addSubview(footerStack)
        footerStack.pinEdges(to: footerBar, horizontal: 18, vertical: 12)

        NSLayoutConstraint.activate([
            scrollView.topAnchor.constraint(equalTo: titlebarContainer.bottomAnchor),
            scrollView.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            scrollView.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            scrollView.bottomAnchor.constraint(equalTo: footerDivider.topAnchor),

            footerDivider.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            footerDivider.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            footerDivider.bottomAnchor.constraint(equalTo: footerBar.topAnchor),

            footerBar.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            footerBar.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            footerBar.bottomAnchor.constraint(equalTo: rootView.bottomAnchor)
        ])
    }

    private func bindCallbacks() {
        tailscaleCard.onCopyLink = { [weak self] in self?.model.copyURL() }

        directCard.onToggleEnabled = { [weak self] in self?.model.setDirectEnabled($0) }
        directCard.onSelectAddress = { [weak self] in self?.model.selectedDirectAddress = $0 }
        directCard.onCopyLink = { [weak self] in self?.model.copyDirectURL() }
        directCard.onRotateToken = { [weak self] in self?.model.rotateDirectToken() }
        directCard.onSetPort = { [weak self] port in
            guard let self else { return nil }
            return await self.model.setDirectPort(port)
        }

        model.onChange = { [weak self] in self?.applyState() }

        let langObs = NotificationCenter.default.addObserver(forName: AppLanguage.didChangeNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in self?.applyState() }
        }
        let updObs = NotificationCenter.default.addObserver(forName: AppUpdater.didChangeNotification, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.updateFooterUpdaterControl()
                self?.notifyDesiredHeight()
            }
        }
        observers = [langObs, updObs]
    }

    func applyState() {
        let lang = AppLanguage.shared
        let permissionsReady = model.screenRecording && model.accessibility

        // Titlebar tabs & right controls
        let tsActive = model.remoteURL != nil && model.networkError == nil
        let dnActive = model.directEnabled && model.directError == nil
        tailscaleTabBtn.update(selected: model.shareTab == .tailscale, active: tsActive)
        directTabBtn.update(selected: model.shareTab == .direct, active: dnActive)
        titlebarTabsContainer.isHidden = !permissionsReady

        let langTip = lang.t("lang.tooltip")
        langButton.toolTip = langTip
        langButton.customAccessibilityLabel = langTip

        let online = tsActive || dnActive
        let ready = online && permissionsReady
        statusLabel.stringValue = !online
            ? lang.t("status.offline")
            : (!permissionsReady
                ? lang.t("status.setupNeeded")
                : (model.connections > 0
                    ? lang.t("status.connected", ["count": "\(model.connections)"])
                    : lang.t("status.ready")))
        let statusColor: NSColor = ready ? .systemGreen : .systemOrange
        statusLabel.textColor = ready ? NSColor.labelColor.withAlphaComponent(0.75) : .systemOrange
        statusDot.style = .fill(statusColor)
        statusPill.style = .fill(statusColor, alpha: 0.11)

        // Share section
        shareTitleLabel.stringValue = lang.t("share.title")
        permissionsBanner.view.isHidden = permissionsReady
        shareCard.isHidden = !permissionsReady
        if !permissionsReady {
            permissionsBanner.update(model: model)
        } else {
            let showTailscale = model.shareTab == .tailscale
            tailscaleCard.view.isHidden = !showTailscale
            directCard.view.isHidden = showTailscale
            if showTailscale {
                tailscaleCard.update(model: model)
            } else {
                directCard.update(model: model)
            }
        }

        // Devices section
        devicesTitleLabel.stringValue = lang.t("devices.title")
        let showSpinner = model.discovering && model.peers.isEmpty
        devicesSpinner.isHidden = !showSpinner
        if showSpinner { devicesSpinner.startAnimation(nil) } else { devicesSpinner.stopAnimation(nil) }

        if let error = model.discoveryError, model.peers.isEmpty {
            emptyCard.isHidden = false
            peersCard.isHidden = true
            clearPeerRowsIfNeeded()
            let showAI = !AITroubleshoot.isSimpleTailscalePrerequisite(error)
            emptyIconView.image = HubTheme.symbolImage("wifi.exclamationmark", size: 22, weight: .regular)
            emptyTitleLabel.stringValue = lang.t("devices.errorTitle")
            emptySubtitleLabel.stringValue = showAI ? lang.t("ai.tailscaleFailed") : error
            emptyAICopyButton.isHidden = !showAI
            if showAI {
                configureAICopyButton(emptyAICopyButton, copied: emptyAICopied, lang: lang)
            } else if emptyAICopied {
                emptyAIResetTask?.cancel()
                emptyAICopied = false
            }
        } else if model.peers.isEmpty {
            emptyCard.isHidden = false
            peersCard.isHidden = true
            clearPeerRowsIfNeeded()
            emptyIconView.image = HubTheme.symbolImage("laptopcomputer.and.iphone", size: 22, weight: .regular)
            emptyTitleLabel.stringValue = model.discovering ? lang.t("devices.looking") : lang.t("devices.emptyTitle")
            emptySubtitleLabel.stringValue = lang.t("devices.emptySub")
            emptyAICopyButton.isHidden = true
            if emptyAICopied {
                emptyAIResetTask?.cancel()
                emptyAICopied = false
            }
        } else {
            emptyCard.isHidden = true
            peersCard.isHidden = false
            syncPeerRows()
        }

        // Footer
        updateFooterUpdaterControl()
        displayErrorLabel.stringValue = model.displayError ?? ""
        displayErrorLabel.isHidden = (model.displayError == nil)

        let checkboxAttrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 12.5),
            .foregroundColor: NSColor.secondaryLabelColor
        ]
        remoteUnlockCheckbox.attributedTitle = NSAttributedString(string: lang.t("footer.remoteUnlock"), attributes: checkboxAttrs)
        remoteUnlockCheckbox.state = model.lockScreenAccess ? .on : .off
        remoteUnlockCheckbox.toolTip = lang.t("footer.remoteUnlockHelp")

        launchAtLoginCheckbox.attributedTitle = NSAttributedString(string: lang.t("footer.launchAtLogin"), attributes: checkboxAttrs)
        launchAtLoginCheckbox.state = model.launchAtLogin ? .on : .off

        notifyDesiredHeight()
    }

    private func makeFooterHoverControl(hoverTint: NSColor, hoverAlpha: CGFloat) -> HubActionControl {
        let btn = HubActionControl()
        btn.wantsLayer = true
        btn.translatesAutoresizingMaskIntoConstraints = false
        btn.tracksHover = true
        btn.focusRingCornerRadius = 6
        btn.layer?.cornerRadius = 6
        btn.layer?.cornerCurve = .continuous
        btn.hoverFill = (hoverTint, 0, hoverAlpha)
        return btn
    }

    private func makeFooterIconButton(symbol: String, size: CGFloat, tint: NSColor, tooltip: String, a11y: String, onClick: @escaping () -> Void) -> NSView {
        let btn = makeFooterHoverControl(hoverTint: tint, hoverAlpha: 0.12)
        let icon = HubTheme.makeSymbolView(symbol, size: size, weight: .semibold, tint: tint)
        btn.addSubview(icon)
        btn.pinSize(width: 24, height: 22)
        icon.pinCenter(in: btn)
        btn.toolTip = tooltip
        btn.customAccessibilityLabel = a11y
        btn.onClick = onClick
        return btn
    }

    private func makeFooterSpinnerBox(tooltip: String) -> NSView {
        let box = NSView()
        box.translatesAutoresizingMaskIntoConstraints = false
        let sp = NSProgressIndicator()
        sp.style = .spinning
        sp.controlSize = .small
        sp.translatesAutoresizingMaskIntoConstraints = false
        sp.startAnimation(nil)
        box.addSubview(sp)
        box.toolTip = tooltip
        box.pinSize(width: 22, height: 22)
        sp.pinCenter(in: box)
        return box
    }

    private func updateFooterUpdaterControl() {
        currentFooterUpdateView?.removeFromSuperview()
        let updater = AppUpdater.shared
        let lang = AppLanguage.shared
        let next: NSView

        switch updater.state {
        case .available(let release):
            let text = lang.t("menu.updateAvailable", ["version": release.version])
            next = makeFooterIconButton(symbol: "arrow.up.circle.fill", size: 16, tint: .controlAccentColor, tooltip: text, a11y: text) {
                updater.install(release: release)
            }
        case .downloading(let version, let progress):
            let ring = CustomDrawView(width: 23, height: 15, content: .progressRing(progress))
            ring.toolTip = lang.t("update.downloading", ["version": version, "pct": "\(Int(progress * 100))"])
            next = ring
        case .verifying:
            next = makeFooterSpinnerBox(tooltip: lang.t("update.verifying"))
        case .installing:
            next = makeFooterSpinnerBox(tooltip: lang.t("update.installing"))
        case .error(let message):
            let a11y = message.isEmpty ? lang.t("menu.checkUpdates") : message
            next = makeFooterIconButton(symbol: "exclamationmark.circle.fill", size: 15, tint: .systemOrange, tooltip: message, a11y: a11y) {
                updater.retryInstall()
            }
        case .idle, .checking:
            let btn = makeFooterHoverControl(hoverTint: .labelColor, hoverAlpha: 0.06)
            let versionLabel = HubTheme.makeLabel("v\(updater.currentVersion)", size: 12, weight: .medium, monospaced: true, color: .secondaryLabelColor)
            let stack = HubTheme.makeStack([versionLabel], orientation: .horizontal, alignment: .centerY, spacing: 5)
            if case .checking = updater.state {
                let sp = NSProgressIndicator()
                sp.style = .spinning
                sp.controlSize = .mini
                sp.startAnimation(nil)
                stack.addArrangedSubview(sp)
            }
            btn.addSubview(stack)
            stack.pinEdges(to: btn, horizontal: 6, vertical: 2)
            btn.hoverLabel = versionLabel
            btn.toolTip = lang.t("menu.checkUpdates")
            btn.customAccessibilityLabel = "v\(updater.currentVersion), \(lang.t("menu.checkUpdates"))"
            btn.onClick = { Task { await AppUpdater.shared.checkForUpdates(manual: true) } }
            next = btn
        }

        footerUpdateBox.addSubview(next)
        NSLayoutConstraint.activate([
            next.leadingAnchor.constraint(equalTo: footerUpdateBox.leadingAnchor),
            next.trailingAnchor.constraint(equalTo: footerUpdateBox.trailingAnchor),
            next.centerYAnchor.constraint(equalTo: footerUpdateBox.centerYAnchor)
        ])
        currentFooterUpdateView = next
    }

    private func showLanguageMenu() {
        let lang = AppLanguage.shared
        let menu = NSMenu()
        for option in LanguagePreference.allCases {
            let item = NSMenuItem(title: lang.label(for: option), action: #selector(selectLanguage(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = option.rawValue
            item.state = (lang.preference == option) ? .on : .off
            menu.addItem(item)
        }
        guard langButton.window != nil else { return }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: -4), in: langButton)
    }

    @objc private func selectLanguage(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let pref = LanguagePreference(rawValue: raw) else { return }
        AppLanguage.shared.preference = pref
    }

    private func removeAllPeerStackSubviews() {
        for view in peersStack.arrangedSubviews {
            peersStack.removeArrangedSubview(view)
            view.removeFromSuperview()
        }
    }

    private func clearPeerRowsIfNeeded() {
        guard !renderedPeerIDs.isEmpty else { return }
        removeAllPeerStackSubviews()
        peerRowsByID.removeAll()
        renderedPeerIDs.removeAll()
    }

    private func syncPeerRows() {
        let lang = AppLanguage.shared
        let newIDs = model.peers.map(\.id)

        if newIDs != renderedPeerIDs {
            let newIDSet = Set(newIDs)
            peerRowsByID = peerRowsByID.filter { newIDSet.contains($0.key) }
            removeAllPeerStackSubviews()

            for (index, peer) in model.peers.enumerated() {
                if index > 0 {
                    peersStack.addArrangedSubview(HubTheme.makeDivider(alpha: 0.45, leadingInset: 60))
                }
                let row: PeerRow
                if let existing = peerRowsByID[peer.id] {
                    row = existing
                } else {
                    let created = PeerRow(
                        peer: peer,
                        incoming: model.isControlled(by: peer.id),
                        isConnecting: model.connectingPeerIDs.contains(peer.id),
                        onConnect: { [weak self] targetPeer in self?.model.connect(to: targetPeer) },
                        onOpenTroubleshooting: { [weak self] in
                            guard let self else { return }
                            NSWorkspace.shared.open(self.troubleshootingURL())
                        }
                    )
                    peerRowsByID[peer.id] = created
                    row = created
                }
                peersStack.addArrangedSubview(row.view)
            }
            renderedPeerIDs = newIDs
        }

        for peer in model.peers {
            peerRowsByID[peer.id]?.update(
                peer: peer,
                incoming: model.isControlled(by: peer.id),
                isConnecting: model.connectingPeerIDs.contains(peer.id),
                lang: lang
            )
        }
    }

    func naturalContentHeight() -> CGFloat {
        rootView.layoutSubtreeIfNeeded()
        documentView.layoutSubtreeIfNeeded()
        let scrollContentHeight = documentView.fittingSize.height
        let footerHeight = max(44, footerBar.fittingSize.height + 1)
        return scrollContentHeight + HubTheme.titlebarHeight + footerHeight
    }

    private func notifyDesiredHeight() {
        let desired = naturalContentHeight()
        if desired > 0 {
            onDesiredHeight?(desired)
        }
    }

    private func troubleshootingURL() -> URL {
        let map = [
            "zh-Hans": "/zh", "zh-Hant": "/zh-tw", "ja": "/ja", "ko": "/ko",
            "de": "/de", "fr": "/fr", "es": "/es", "pt": "/pt"
        ]
        let prefix = map[AppLanguage.shared.resolvedCode] ?? ""
        return URL(string: "https://tailremote.com\(prefix)/docs#troubleshooting")!
    }

    @objc private func toggleRemoteUnlock(_ sender: NSButton) {
        let desired = sender.state == .on
        sender.state = model.lockScreenAccess ? .on : .off
        model.setLockScreenAccess(desired)
    }

    @objc private func toggleLaunchAtLogin(_ sender: NSButton) {
        let desired = sender.state == .on
        sender.state = model.launchAtLogin ? .on : .off
        model.setLaunchAtLogin(desired)
    }

    private func copyDiscoveryErrorForAI() {
        guard let err = model.discoveryError else { return }
        let status = "tailscaleURL=\(model.remoteURL ?? "none"), directEnabled=\(model.directEnabled)"
        AITroubleshoot.copyPrompt(context: "Tailscale peer discovery", error: err, status: status)
        emptyAICopied = true
        configureAICopyButton(emptyAICopyButton, copied: true, lang: AppLanguage.shared)
        emptyAIResetTask?.cancel()
        emptyAIResetTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 2_000_000_000)
            guard !Task.isCancelled, let self else { return }
            self.emptyAICopied = false
            configureAICopyButton(self.emptyAICopyButton, copied: false, lang: AppLanguage.shared)
        }
    }
}
