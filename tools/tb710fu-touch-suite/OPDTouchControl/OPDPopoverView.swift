// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M3: Compact Clear Liquid Glass Menu Bar Popover (<= 295 pt, zero scroll in landscape)
// and shared demand-driven OPDTelemetryStore.

import AppKit
import Combine
import Foundation
import SwiftUI

let kOPDSmmuCbs: [Int] = [0, 3, 7, 8, 9, 78, 79]
let kOPDSmmuLabels: [String] = ["CB0", "CB3", "CB7", "CB8", "CB9", "CB78", "CB79"]

extension OPDCoreTelemetrySample {
    var batteryNetText: String {
        guard batteryPowerValid else { return "—" }
        return String(format: powerMw > 0 ? "+%.2f W" : "%.2f W", Double(powerMw) / 1000)
    }

    var batteryStateText: String {
        guard batteryPowerValid else { return "读数未知" }
        if batteryCharging { return "充电中" }
        if usbOnline { return "未充电" }
        return dischg ? "放电中" : "未充电"
    }

    var usbInputText: String {
        if usbBelowBattery { return "USB 与电池读数不一致" }
        guard usbInputPowerValid else {
            if usbOnline && vbusMv > 0 { return String(format: "USB %.2f V · 电流未知", Double(vbusMv) / 1000) }
            return "USB 输入 —"
        }
        return String(format: "USB 输入 %.2f W", Double(vbusMv) * Double(ibusMa) / 1_000_000)
    }

    var tbContractText: String {
        guard tbContractValid else { return tbUsbType }
        return String(format: "%@ · 请求 %.2f V × %.2f A（%.1f W）", tbUsbType,
                      Double(tbRequestMv) / 1000, Double(tbRequestMa) / 1000, Double(tbRequestMw) / 1000)
    }

    var tbProcessorText: String {
        let cpu = String(format: "CPU %.0f%%", cpuTotalUsage * 100)
        let gpu = gpuUp ? "GPU \(gpuBusyPct)%" : "GPU —"
        return "\(cpu) · \(gpu)"
    }

    var tbTemperatureText: String {
        guard tbBatTempValid else { return "电池温度 —" }
        return String(format: "电池 %.1f°C", batTempC)
    }

    var batteryDetailText: String {
        let level = batValid ? "\(socPct)%" : "—"
        if usbOnline { return "\(level) · \(usbInputText)" }
        guard batteryPowerValid else { return level }
        return "\(level) · \(ibatMa) mA · \(String(format: "%.2fV", Double(vbatMv) / 1000))"
    }
}

enum OPDHistoryWindow: Int, CaseIterable, Identifiable {
    case oneMin = 60
    case fiveMin = 300
    case fifteenMin = 900

    var id: Int { rawValue }
    var label: String {
        switch self {
        case .oneMin: return "60s"
        case .fiveMin: return "5m"
        case .fifteenMin: return "15m"
        }
    }
}

@MainActor
final class OPDTelemetryStore: ObservableObject {
    let bridge = OPDTelemetryBridge()

    @Published var sample: OPDCoreTelemetrySample = OPDCoreTelemetrySample()
    @Published var subsystems: [OPDSubsysEntry] = []
    @Published var history: [OPDTelemetryHistoryPoint] = []
    @Published var historyWindow: OPDHistoryWindow = .oneMin {
        didSet { reloadHistory() }
    }

    @Published var torch = false
    @Published var doubleTap = false
    @Published var pen = false
    let penConnection = LenovoPenConnection()
    let penPressureTest = TBPenPressureTest()
    let penAssist = TBPenAssistModel()
    let audioOutput = TBOutputModel()
    @Published private(set) var penStatus = TBPenStatus()
    @Published var penNotices = UserDefaults.standard.object(forKey: "TB.penNotices") as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(penNotices, forKey: "TB.penNotices")
            resetPenNotices()
        }
    }
    @Published var autoConnectPen = UserDefaults.standard.bool(forKey: "TB.penDockConnect") {
        didSet {
            UserDefaults.standard.set(autoConnectPen, forKey: "TB.penDockConnect")
            if !autoConnectPen { penConnection.stopDockSearch() }
            reconcilePenTimer()
            if currentMode >= 2 { refreshPenDock() }
        }
    }
    @Published var readPenBattery = UserDefaults.standard.bool(forKey: "TB.readPenBattery") {
        didSet {
            UserDefaults.standard.set(readPenBattery, forKey: "TB.readPenBattery")
            if readPenBattery && penStarted && pen && desktopSuspensions.isEmpty { TBPenBattery.shared.start() }
            else {
                TBPenBattery.shared.stop()
                onPenNotice?(nil)
            }
        }
    }
    var onPenNotice: ((TBPenBanner?) -> Void)?
    private var penNotice = TBPenNotice()
    private var penNVT = TBPenNVT()
    private var penTimer: Timer?
    private var penStarted = false
    private var desktopSuspensions = Set<String>()
    private var penSubscriptions = Set<AnyCancellable>()
    @Published var alsEnable: Bool = false
    @Published var chargeLimitOn: Bool = false
    @Published var chargeLimitPct: Int = 80
    @Published var hallEnable: Bool = false
    // On-demand 120Hz frame pacing depth (false = mode 1 light, true = mode 2 full)
    @Published var fbPerfDeep: Bool = false

    // Optional menu bar compact indicator (default OFF -> 0 Hz polling when windows closed)
    @Published var showMenuBarMetrics: Bool {
        didSet {
            UserDefaults.standard.set(showMenuBarMetrics, forKey: "OPDShowMenuBarMetrics")
            reconcilePolling()
            onMenuBarMetricsChanged?(self)
        }
    }

    var onMenuBarMetricsChanged: ((OPDTelemetryStore) -> Void)?
    var onControlSwitchesChanged: (() -> Void)?

    private var popoverVisible = false
    private var mainWindowVisible = false
    private var mainWindowSection = OPDControlCenterSection.overview
    private var mainWindowCovered = false
    private var windowNeedsSamples: Bool { mainWindowVisible && !mainWindowCovered }
    private var needsSubsystems: Bool { windowNeedsSamples && mainWindowSection == .overview }
    private var currentMode: Int = 0 // 0=off, 1=menubar(3s), 2=popover(1s), 3=window(1s+subsys)
    private var fbPerfOwned = false
    private var fbPerfAppliedMode: Int32 = -1

    init() {
        self.showMenuBarMetrics = UserDefaults.standard.bool(forKey: "OPDShowMenuBarMetrics")
        bridge.onSampleUpdated = { [weak self] s, subs in
            // The bridge has already validated the request on the main queue.
            // Apply it before a later stop, sleep or control change can interleave.
            MainActor.assumeIsolated {
                guard let self else { return }
                self.sample = s
                if !subs.isEmpty || !self.subsystems.isEmpty { self.subsystems = subs }
                if self.currentMode >= 2 {
                    // A sample queued before a fast dock edge can trail the
                    // main-queue notification. Recheck only conflicting edges.
                    let line = s.tbPenStatus ?? ""
                    let changed = TBPenStatus(line).mask != self.penStatus.mask
                    self.acceptPen(changed ? self.bridge.readPenStatus() : line)
                }
                self.reloadHistory()
                if s.kernelAvailable {
                    let changed = self.applyAccessories((s.tbTorchOn, s.tbDoubleTapOn, s.tbPenOn)) ||
                                  (self.alsEnable != s.alsAutoOn) ||
                                  (self.chargeLimitOn != s.chgLimitOn) ||
                                  (s.chgLimitPct > 0 && self.chargeLimitPct != Int(s.chgLimitPct)) ||
                                  (self.hallEnable != s.hallEnable)
                    if self.alsEnable != s.alsAutoOn { self.alsEnable = s.alsAutoOn }
                    if self.chargeLimitOn != s.chgLimitOn { self.chargeLimitOn = s.chgLimitOn }
                    if s.chgLimitPct >= 60 && s.chgLimitPct <= 95 && self.chargeLimitPct != Int(s.chgLimitPct) {
                        self.chargeLimitPct = Int(s.chgLimitPct)
                    }
                    if self.hallEnable != s.hallEnable { self.hallEnable = s.hallEnable }
                    if changed {
                        self.onControlSwitchesChanged?()
                    }
                }
                if self.showMenuBarMetrics {
                    self.onMenuBarMetricsChanged?(self)
                }
            }
        }
        refreshSwitchesFromKernel()
    }

    @discardableResult
    private func refreshAccessories() -> Bool {
        applyAccessories((bridge.readTorch(), bridge.readDoubleTap(), bridge.readPen()))
    }

    private func applyAccessories(_ values: (Bool, Bool, Bool)) -> Bool {
        guard values != (torch, doubleTap, pen) else { return false }
        let penChanged = pen != values.2
        let lightChanged = torch != values.0
        (torch, doubleTap, pen) = values
        if penChanged && penStarted {
            penAssist.follow(pen: pen, paused: !desktopSuspensions.isEmpty)
            if readPenBattery && pen && desktopSuspensions.isEmpty { TBPenBattery.shared.start() }
            else { TBPenBattery.shared.stop() }
            penNVT = TBPenNVT()
        }
        if !pen {
            penPressureTest.stop()
            penConnection.stopDockSearch()
            penConnection.suspend()
        }
        if lightChanged { reconcilePolling() }
        return true
    }

    private func controlDidChange() {
        // A read started before this write can carry the old switch value.
        if currentMode > 0 { bridge.sampleNowIncludeSubsystems(needsSubsystems) }
        onControlSwitchesChanged?()
    }

    func restoreBoardSettings() {
        let prefs = UserDefaults.standard
        let awake = prefs.object(forKey: "TBKeepAwake") as? Bool ?? !bridge.readHallEnable()
        setHallEnable(!awake)
        for action in ["pen", "doubleTap"] {
            if let on = prefs.object(forKey: "TB." + action) as? Bool { setAccessory(action, on) }
        }
        refreshSwitchesFromKernel()
        startPenMonitoring()
    }

    // Only the signed-in session calls restoreBoardSettings.
    private func startPenMonitoring() {
        guard !penStarted else { return }
        penStarted = true
        penAssist.follow(pen: pen, paused: !desktopSuspensions.isEmpty)
        NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)
            .sink { [weak self] _ in
                Task { @MainActor in self?.penAssist.refresh() }
            }.store(in: &penSubscriptions)
        NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.didTerminateApplicationNotification)
            .sink { [weak self] note in
                guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication,
                      app.bundleIdentifier == "org.unixnu.tb710fu.TBPenPressure" else { return }
                Task { @MainActor in self?.penAssist.refresh() }
            }.store(in: &penSubscriptions)
        // TBPenBattery publishes on the main actor. A change of connection
        // can indicate a different pen. Never resurrect the previous cache.
        TBPenBattery.shared.$verified.removeDuplicates().sink { [weak self] model in
            self?.penConnection.systemModelChanged(model)
        }.store(in: &penSubscriptions)
        TBPenBattery.shared.$connected.dropFirst().sink { [weak self] _ in
            self?.penNVT = TBPenNVT()
        }.store(in: &penSubscriptions)
        if readPenBattery && pen && desktopSuspensions.isEmpty { TBPenBattery.shared.start() }
        let workspace = NSWorkspace.shared.notificationCenter
        for (name, key, paused) in [
            (NSWorkspace.screensDidSleepNotification, "display", true),
            (NSWorkspace.screensDidWakeNotification, "display", false),
            (NSWorkspace.sessionDidResignActiveNotification, "session", true),
            (NSWorkspace.sessionDidBecomeActiveNotification, "session", false)
        ] {
            workspace.publisher(for: name).sink { [weak self] _ in
                Task { @MainActor in self?.setDesktopPaused(key, paused) }
            }.store(in: &penSubscriptions)
        }
        resetPenNotices()
    }

    func setDesktopPaused(_ key: String, _ paused: Bool) {
        guard desktopSuspensions.contains(key) != paused else { return }
        if paused { desktopSuspensions.insert(key) }
        else { desktopSuspensions.remove(key) }
        if penStarted { penAssist.follow(pen: pen, paused: !desktopSuspensions.isEmpty) }
        if paused {
            penPressureTest.stop()
            penNVT = TBPenNVT()
            penStatus = TBPenStatus()
            if readPenBattery { TBPenBattery.shared.stop() }
            penConnection.suspend()
        } else if penStarted && pen && readPenBattery && desktopSuspensions.isEmpty {
            TBPenBattery.shared.start()
        }
        resetPenNotices()
        reconcilePolling()
    }

    private func resetPenNotices() {
        penNotice = TBPenNotice()
        onPenNotice?(nil)
        reconcilePenTimer()
    }

    // Reuse foreground samples. While hidden, read one bounded sysctl on
    // supported kernels only, without starting full device telemetry.
    private func reconcilePenTimer() {
        penTimer?.invalidate()
        penTimer = nil
        guard penStarted, penNotices || autoConnectPen, desktopSuspensions.isEmpty, currentMode < 2 else { return }
        acceptPen(bridge.readPenStatus())
        guard penStatus.hasHall else { return }
        let timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            Task { @MainActor in
                guard let self, self.penTimer != nil else { return }
                self.acceptPen(self.bridge.readPenStatus())
            }
        }
        timer.tolerance = 0.15
        penTimer = timer
    }

    func penPower(_ battery: TBPenBattery) -> TBPenPower {
        TBPenPower(enabled: readPenBattery, connected: battery.connected,
                   level: battery.level, charging: battery.charging, mask: penStatus.mask,
                   nvt: penNVT.forDisplay(at: ContinuousClock.now), dock: penStatus.dock)
    }

    func refreshPenDock() {
        guard penStarted, desktopSuspensions.isEmpty, penNotices || readPenBattery || autoConnectPen || currentMode >= 2 else { return }
        acceptPen(bridge.readPenStatus())
    }

    private func acceptPen(_ line: String) {
        guard penStarted, desktopSuspensions.isEmpty else { return }
        let next = TBPenStatus(line)
        let now = ContinuousClock.now
        let old = penPower(TBPenBattery.shared)
        let leaving = next.mask == 0 && next.enabled && !next.inRange && old.historical &&
            (next.penType == -1 || next.penType == penStatus.penType)
        let lastDetail = leaving ? old.detail : nil
        if next.mask.map({ $0 > 0 }) != penStatus.mask.map({ $0 > 0 }) {
            TBPenBattery.shared.dockChanged(attached: (next.mask ?? 0) > 0)
        }
        penNVT.observe(next, at: now)
        if penStatus != next { penStatus = next }
        penConnection.observeDock(next, allowed: autoConnectPen && pen, reader: bridge)
        guard penNotices, next.hasHall else {
            penNotice = TBPenNotice()
            onPenNotice?(nil)
            return
        }
        // One Hall channel takes 200 ms to settle. Do not replace the last
        // confirmed position with a missing sample during that interval.
        if next.dock.settling { return }
        if next.mask == nil { onPenNotice?(nil) }
        let power = penPower(TBPenBattery.shared)
        let live = power.level != nil && !power.historical
        guard let title = penNotice.update(mask: next.mask, charging: power.charging,
                                           hasLevel: live, state: power.state, now: now) else { return }
        onPenNotice?(TBPenBanner(title, attached: (next.mask ?? 0) > 0, power: power, previous: lastDetail))
    }

    func setAccessory(_ action: String, _ on: Bool) {
        let ok: Bool
        switch action {
        case "pen": ok = bridge.setPen(on)
        case "doubleTap": ok = bridge.setDoubleTap(on)
        case "torch": ok = bridge.setTorch(on)
        default: return
        }
        if ok && action != "torch" { UserDefaults.standard.set(on, forKey: "TB." + action) }
        refreshAccessories()
        controlDidChange()
    }

    func refreshSwitchesFromKernel() {
        refreshAccessories()
        alsEnable = bridge.readAlsEnable()
        let cl = Int(bridge.readChargeLimit())
        if cl >= 60 && cl <= 95 {
            chargeLimitOn = true
            chargeLimitPct = cl
        } else {
            chargeLimitOn = false
        }
        hallEnable = bridge.readHallEnable()
    }

    func setAlsEnable(_ on: Bool) {
        if bridge.setAlsEnable(on) {
            alsEnable = bridge.readAlsEnable()
            controlDidChange()
        }
    }

    func setChargeLimit(enabled: Bool, pct: Int? = nil) {
        let targetPct = min(max(pct ?? chargeLimitPct, 60), 95)
        let val: Int32 = enabled ? Int32(targetPct) : 0
        if bridge.setChargeLimit(val) {
            chargeLimitOn = enabled
            chargeLimitPct = targetPct
            controlDidChange()
        }
    }

    func setHallEnable(_ on: Bool) {
        if bridge.setHallEnable(on) {
            hallEnable = bridge.readHallEnable()
            UserDefaults.standard.set(!hallEnable, forKey: "TBKeepAwake")
            controlDidChange()
        }
    }

    func setFbPerfDeep(_ deep: Bool) {
        fbPerfDeep = deep
        reconcileFbPerf()
        if desktopSuspensions.isEmpty && (windowNeedsSamples || popoverVisible) {
            bridge.sampleNowIncludeSubsystems(needsSubsystems)
        }
    }

    private func reconcileFbPerf() {
        let shouldRun = desktopSuspensions.isEmpty && (needsSubsystems || popoverVisible)
        if shouldRun {
            let desired: Int32 = fbPerfDeep ? 2 : 1
            if !fbPerfOwned {
                let cur = bridge.readFbPerfMode()
                if cur == 0 {
                    if bridge.setFbPerfMode(desired) {
                        fbPerfOwned = true
                        fbPerfAppliedMode = desired
                    }
                }
                // If cur > 0, an external probe (e.g. serial `fb perf reset`) owns it; don't override or stop it.
            } else if fbPerfAppliedMode != desired {
                if bridge.setFbPerfMode(desired) {
                    fbPerfAppliedMode = desired
                }
            }
        } else if fbPerfOwned {
            _ = bridge.setFbPerfMode(0)
            fbPerfOwned = false
            fbPerfAppliedMode = 0
        }
    }

    func setPopoverVisible(_ visible: Bool) {
        if visible { refreshSwitchesFromKernel(); onControlSwitchesChanged?() }
        popoverVisible = visible
        reconcilePolling()
    }

    func setMainWindowSection(_ section: OPDControlCenterSection) {
        guard mainWindowSection != section else { return }
        mainWindowSection = section
        if mainWindowVisible { reconcilePolling() }
    }

    func setMainWindowVisible(_ visible: Bool) {
        mainWindowVisible = visible
        reconcilePolling()
    }

    func setMainWindowCovered(_ covered: Bool) {
        guard mainWindowCovered != covered else { return }
        mainWindowCovered = covered
        if mainWindowVisible { reconcilePolling() }
    }

    func reconcilePolling() {
        audioOutput.polling.pageVisible = windowNeedsSamples && mainWindowSection == .audio && desktopSuspensions.isEmpty
        if !windowNeedsSamples || mainWindowSection != .pen { penPressureTest.stop() }
        let desired: Int
        // Only Overview draws subsystem graphs. Editing text, touch settings
        // and audio needs no 1 Hz system-wide scan or active frame counters.
        let needsSensors = windowNeedsSamples && [.display, .power, .pen].contains(mainWindowSection)
        if !desktopSuspensions.isEmpty { desired = 0 }
        else if needsSubsystems { desired = 3 }
        else if popoverVisible || needsSensors { desired = 2 }
        else if showMenuBarMetrics || torch { desired = 1 }
        else { desired = 0 }

        reconcileFbPerf()
        guard desired != currentMode else { return }
        currentMode = desired
        reconcilePenTimer()
        switch desired {
        case 3:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: true)
        case 2:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: false)
        case 1:
            bridge.startPolling(withInterval: 3.0, includeSubsystems: false)
        default:
            bridge.pauseScheduledPolling()
        }
    }

    func stop() {
        audioOutput.polling.pageVisible = false
        penAssist.follow(pen: false, paused: true)
        penPressureTest.stop()
        if penStarted && readPenBattery { TBPenBattery.shared.stop() }
        penConnection.suspend()
        penStarted = false
        penNVT = TBPenNVT()
        penSubscriptions.removeAll()
        resetPenNotices()
        mainWindowVisible = false
        popoverVisible = false
        currentMode = 0
        reconcileFbPerf()
        bridge.stopPolling()
    }

    func reloadHistory() {
        history = bridge.history(forWindowSeconds: historyWindow.rawValue)
    }

    func subsys(id: String) -> OPDSubsysEntry? {
        subsystems.first(where: { $0.subsysId == id })
    }

    var menuBarMetricsTitle: String {
        guard showMenuBarMetrics, sample.kernelAvailable else { return "" }
        let w = abs(Double(sample.powerMw)) / 1000.0
        let t = sample.tsensMaxC
        if sample.tbPower {
            let watts = sample.batteryPowerValid ? String(format: "%.1fW", Double(sample.powerMw) / 1000) : "—"
            return sample.tbBatTempValid ? "电池 \(watts) · \(String(format: "%.0f°C", sample.batTempC))" : "电池 \(watts)"
        }
        if t > -50 {
            return String(format: "%.1fW · %.0f°C", w, t)
        }
        return String(format: "%.1fW", w)
    }
}

// MARK: - Compact Sparkline & Bar Primitives (Zero-Dependency Canvas)

struct OPDSparklineView: View {
    let values: [Double]
    let color: Color
    let minVal: Double?
    let maxVal: Double?
    var fillOpacity: Double = 0.24

    var body: some View {
        Canvas { ctx, size in
            guard values.count >= 2, size.width > 2, size.height > 2 else { return }
            let lo = minVal ?? (values.min() ?? 0)
            let rawHi = maxVal ?? (values.max() ?? 1)
            let hi = max(rawHi, lo + 0.001)
            let stepX = size.width / CGFloat(values.count - 1)

            var line = Path()
            for (i, v) in values.enumerated() {
                let x = CGFloat(i) * stepX
                let frac = min(max((v - lo) / (hi - lo), 0), 1)
                let y = size.height - frac * (size.height - 2) - 1
                if i == 0 { line.move(to: CGPoint(x: x, y: y)) }
                else { line.addLine(to: CGPoint(x: x, y: y)) }
            }
            var area = line
            area.addLine(to: CGPoint(x: size.width, y: size.height))
            area.addLine(to: CGPoint(x: 0, y: size.height))
            area.closeSubpath()

            ctx.fill(area, with: .linearGradient(
                Gradient(colors: [color.opacity(fillOpacity), color.opacity(0.02)]),
                startPoint: CGPoint(x: 0, y: 0),
                endPoint: CGPoint(x: 0, y: size.height)
            ))
            ctx.stroke(line, with: .color(color), lineWidth: 1.5)
        }
    }
}

struct OPDDualSparklineView: View {
    let rx: [Double]
    let tx: [Double]

    var body: some View {
        let peak = max((rx.max() ?? 0), (tx.max() ?? 0), 10.0)
        ZStack {
            OPDSparklineView(values: rx, color: .blue, minVal: 0, maxVal: peak, fillOpacity: 0.25)
            OPDSparklineView(values: tx, color: .purple, minVal: 0, maxVal: peak, fillOpacity: 0.16)
        }
    }
}

struct OPDBatteryLimitBar: View {
    let socPct: Int
    let limitOn: Bool
    let limitPct: Int
    let charging: Bool

    var body: some View {
        GeometryReader { geo in
            let w = max(geo.size.width, 10)
            let socFrac = CGFloat(min(max(socPct, 0), 100)) / 100.0
            let limFrac = CGFloat(min(max(limitPct, 60), 95)) / 100.0
            let fillColor: Color = socPct <= 15 ? .red : (charging ? .green : .white)

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(Color.white.opacity(0.22))
                    .frame(height: 5)
                Capsule()
                    .fill(fillColor.opacity(0.95))
                    .frame(width: max(w * socFrac, 4), height: 5)
                if limitOn {
                    Rectangle()
                        .fill(Color.yellow)
                        .frame(width: 2, height: 9)
                        .offset(x: max(0, min(w - 2, w * limFrac - 1)))
                }
            }
            .frame(height: 9)
        }
        .frame(height: 9)
    }
}

// MARK: - Main Slim Menu Bar Popover (<= 295 pt, Crystal-Clear Liquid Glass)

@available(macOS 26.0, *)
struct OPDPopoverView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    let onDismiss: () -> Void
    let onOpenMainWindow: (OPDControlCenterSection) -> Void
    let onHeightChange: (CGFloat) -> Void

    private var s: OPDCoreTelemetrySample { telemetry.sample }
    private var recent40: [OPDTelemetryHistoryPoint] { Array(telemetry.history.suffix(40)) }
    private var budgetMs: Double {
        let hz = Double(max(Int(s.dpuRefreshHz), 60))
        return 1000.0 / hz
    }

    var body: some View {
        GlassEffectContainer(spacing: 7) {
            VStack(spacing: 7) {
                // 1. Power & Battery
                powerCard
                if s.tbPower {
                    tbLiveCard
                } else if s.kernelAvailable {
                    socCard
                    frameAndWifiCard
                }
                healthAndEntryRow
                boardControls
            }
        }
        .padding(8)
        .frame(width: 348)
        .fixedSize(horizontal: true, vertical: true)
        .onGeometryChange(for: CGFloat.self) { $0.size.height } action: { h in
            onHeightChange(h)
        }
        .environment(\.colorScheme, .dark)
    }

    private var powerCard: some View {
        let powerW = abs(Double(s.powerMw)) / 1000.0
        let charging = s.tbPower ? s.batteryCharging : (s.usbOnline && !s.dischg && !s.chgLimitPaused)
        let watts = recent40.map(\.powerW).filter(\.isFinite)
        let peak = max(watts.map { abs($0) }.max() ?? 4.0, 4.0)
        return VStack(spacing: 5) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(spacing: 4) {
                        Image(systemName: charging ? "bolt.batteryblock.fill" : "battery.75percent")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(charging ? .green : .white.opacity(0.85))
                        Text(s.tbPower ? "电池 \(s.batteryNetText)" : String(format: "%.2f W", powerW))
                            .font(.system(size: 16, weight: .bold, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white)
                            .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                        if s.tbPower {
                            Text(s.batteryStateText)
                                .font(.system(size: 10, weight: .medium))
                                .foregroundStyle(.white.opacity(0.85))
                        }
                    }
                    .lineLimit(1)
                    .minimumScaleFactor(0.82)
                    Text(s.tbPower ? s.batteryDetailText : "\(s.socPct)% · \(s.ibatMa) mA · \(String(format: "%.2fV", Double(s.vbatMv) / 1000.0))")
                        .font(.system(size: 10, weight: .medium).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.78))
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                OPDSparklineView(
                    values: watts,
                    color: charging ? .green : (powerW > 5.0 ? .orange : .mint),
                    minVal: s.tbPower ? -peak : 0,
                    maxVal: peak
                )
                .frame(width: 112, height: 26)
            }
            if s.tbPower && s.usbOnline {
                Text(s.tbContractText)
                    .font(.system(size: 10, weight: .medium).monospacedDigit())
                    .foregroundStyle(.white.opacity(0.9))
                    .lineLimit(1)
                    .minimumScaleFactor(0.75)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            OPDBatteryLimitBar(
                socPct: Int(s.socPct),
                limitOn: s.chgLimitOn,
                limitPct: Int(s.chgLimitPct),
                charging: charging
            )
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var tbLiveCard: some View {
        VStack(spacing: 5) {
            HStack {
                Label(s.tbProcessorText, systemImage: "cpu")
                Spacer()
                Text(s.tbModeText)
            }
            HStack {
                Label("↓\(fmtRate(s.wifiRxBps / 1024)) · ↑\(fmtRate(s.wifiTxBps / 1024))", systemImage: "wifi")
                Spacer()
                Text(s.tbTemperatureText)
            }
            Button {
                onDismiss()
                onOpenMainWindow(.pen)
            } label: {
                TBPenAccessoryView(telemetry: telemetry, compact: true)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityHint("打开手写笔设置")
        }
        .font(.system(size: 11, weight: .medium).monospacedDigit())
        .foregroundStyle(.white.opacity(0.92))
        .lineLimit(1)
        .minimumScaleFactor(0.8)
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var socCard: some View {
        let tColor: Color = s.tsensMaxC >= 85 ? .red : (s.tsensMaxC >= 70 ? .orange : .green)
        return VStack(spacing: 4) {
            HStack {
                Label("SoC 频率", systemImage: "cpu")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.88))
                Spacer()
                Text(s.tsensMaxC > -50 ? String(format: "峰值 %.1f°C", s.tsensMaxC) : "TSENS --")
                    .font(.system(size: 10, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(tColor)
                    .padding(.horizontal, 6)
                    .padding(.vertical, 1.5)
                    .background(Color.black.opacity(0.26), in: Capsule())
            }
            HStack(spacing: 8) {
                miniFreqBar(label: "Perf", mhz: Int(s.cpuPerfMhz), maxMhz: 3321, color: .blue)
                miniFreqBar(label: "Prime", mhz: Int(s.cpuPrimeMhz), maxMhz: 3802, color: .purple)
                miniFreqBar(label: "GPU", mhz: Int(s.gpuMhz), maxMhz: 1225, color: .mint)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private func miniFreqBar(label: String, mhz: Int, maxMhz: Int, color: Color) -> some View {
        let frac = CGFloat(min(max(Double(mhz) / Double(maxMhz), 0), 1))
        return VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(label)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.75))
                Spacer()
                Text(mhz >= 1000 ? String(format: "%.2fG", Double(mhz) / 1000.0) : "\(mhz)M")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(.white)
            }
            GeometryReader { geo in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.white.opacity(0.20)).frame(height: 4)
                    Capsule().fill(color).frame(width: max(geo.size.width * frac, 3), height: 4)
                }
            }
            .frame(height: 4)
        }
        .frame(maxWidth: .infinity)
    }

    private var frameAndWifiCard: some View {
        let p99s = recent40.suffix(24).map(\.frameP99Ms)
        let rxKB = s.wifiRxBps / 1024.0
        let txKB = s.wifiTxBps / 1024.0
        return HStack(spacing: 10) {
            // Frame pacing mini bar strip
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("\(s.dpuRefreshHz)Hz")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text(s.fbPerfActive ? String(format: "P99 %.1fms", s.frameP99Ms) : "未采样")
                        .font(.system(size: 9.5, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(!s.fbPerfActive ? .white.opacity(0.55) : (s.frameP99Ms > budgetMs * 1.15 ? .orange : .white.opacity(0.8)))
                }
                Canvas { ctx, size in
                    let maxMs = max(budgetMs * 2.0, 16.6)
                    let budgetY = size.height - CGFloat(budgetMs / maxMs) * size.height
                    var ref = Path()
                    ref.move(to: CGPoint(x: 0, y: budgetY))
                    ref.addLine(to: CGPoint(x: size.width, y: budgetY))
                    ctx.stroke(ref, with: .color(.red.opacity(0.65)), style: StrokeStyle(lineWidth: 1, dash: [3, 2]))

                    let n = max(p99s.count, 1)
                    let bw = max((size.width - CGFloat(n - 1) * 1.5) / CGFloat(n), 2)
                    for (i, v) in p99s.enumerated() {
                        let frac = min(max(v / maxMs, 0.04), 1.0)
                        let bh = CGFloat(frac) * size.height
                        let x = CGFloat(i) * (bw + 1.5)
                        let rect = CGRect(x: x, y: size.height - bh, width: bw, height: bh)
                        let col: Color = v > budgetMs * 1.3 ? .red : (v > budgetMs * 1.05 ? .orange : .green)
                        ctx.fill(Path(roundedRect: rect, cornerRadius: 1), with: .color(col.opacity(0.9)))
                    }
                }
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)

            Rectangle().fill(Color.white.opacity(0.18)).frame(width: 0.75, height: 32)

            // Wi-Fi RX/TX mini sparkline
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("Wi-Fi")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text("↓\(fmtRate(rxKB)) ↑\(fmtRate(txKB))")
                        .font(.system(size: 9, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.8))
                        .lineLimit(1)
                }
                OPDDualSparklineView(
                    rx: recent40.map(\.wifiRxKBps),
                    tx: recent40.map(\.wifiTxKBps)
                )
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    var healthAndEntryRow: some View {
        HStack(spacing: 6) {
            if s.tbPower {
                Label(s.dpuRefreshHz > 0 ? "\(s.dpuRefreshHz) Hz" : "内屏", systemImage: "display")
                    .font(.system(size: 10.5, weight: .medium))
                    .padding(.horizontal, 8).frame(height: 28)
                    .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)
                if let lock = store.onLockScreen {
                    Button(action: lock) {
                        Label("锁屏", systemImage: "lock.fill")
                            .font(.system(size: 10.5, weight: .semibold))
                            .lineLimit(1)
                            .fixedSize()
                            .foregroundStyle(.white)
                            .padding(.horizontal, 9)
                            .frame(height: 28)
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                    .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
                    .help("立即锁屏")
                }
            } else {
            // 7-channel SMMU LED strip
            HStack(spacing: 3.5) {
                ForEach(0..<kOPDSmmuCbs.count, id: \.self) { i in
                    let cb = kOPDSmmuCbs[i]
                    let fsr: UInt32 = i < s.smmuCbFsr.count ? s.smmuCbFsr[i].uint32Value : 0xFFFF_FFFF
                    let present = OPDTelemetryBridge.smmuFsrIsPresent(fsr)
                    let fault = OPDTelemetryBridge.smmuFsrIsFault(fsr, forCb: Int32(cb))
                    Circle()
                        .fill(!present ? Color.white.opacity(0.32) : (fault ? Color.red : Color.green))
                        .frame(width: fault ? 7.5 : 6, height: fault ? 7.5 : 6)
                        .help("\(kOPDSmmuLabels[i]): FSR=0x\(String(fsr, radix: 16))")
                }
                if s.smmuErrCount > 0 {
                    Text("ERR \(s.smmuErrCount)")
                        .font(.system(size: 9, weight: .bold).monospacedDigit())
                        .foregroundStyle(.red)
                        .lineLimit(1)
                        .fixedSize()
                } else {
                    Text("SMMU")
                        .font(.system(size: 9, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .lineLimit(1)
                        .fixedSize()
                }
            }
            .padding(.horizontal, 8)
            .frame(height: 28)
            .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)

            }
            Button(action: {
                onDismiss()
                confirmAndSwitchToWin11()
            }) {
                Label("Win11", systemImage: "arrow.triangle.2.circlepath")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
            .help("重启进入 Win11 (Slot A)")
            Spacer(minLength: 2)

            Button {
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Label("完整面板…", systemImage: "gauge.with.dots.needle.67percent")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                onDismiss()
                onOpenMainWindow(.touch)
            } label: {
                Label("设置…", systemImage: "gearshape.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private func tile(_ label: String, _ icon: String, _ on: Bool, action: @escaping (Bool) -> Void) -> some View {
        Button { action(!on) } label: {
            Label(label, systemImage: icon)
                .font(.system(size: 11, weight: .medium))
                .frame(maxWidth: .infinity, minHeight: 34)
                .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .glassEffect(.clear.tint(on ? .blue.opacity(0.68) : kCCGlassTint).interactive(), in: .capsule)
        .accessibilityValue(on ? "已开启" : "已关闭")
    }

    private var boardControls: some View {
        LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 3), spacing: 6) {
            tile("自动亮度", "sun.max", telemetry.alsEnable, action: telemetry.setAlsEnable)
            tile("自动旋转", "rotate.right", store.autoRotateEnable && !store.rotationLocked) { enabled in
                if enabled { store.bridge.setRotationLockedValue(false) }
                store.bridge.setAutoRotateEnableValue(enabled)
            }
            tile("手电筒", "flashlight.on.fill", telemetry.torch) { telemetry.setAccessory("torch", $0) }
            tile("双击亮屏", "hand.tap", telemetry.doubleTap) { telemetry.setAccessory("doubleTap", $0) }
            tile("手写笔", "pencil.tip", telemetry.pen) { telemetry.setAccessory("pen", $0) }
            tile("熄屏联网", "wifi", !telemetry.hallEnable) { telemetry.setHallEnable(!$0) }
        }
    }

    private func confirmAndSwitchToWin11() {
        DispatchQueue.main.async {
            NSApp.activate(ignoringOtherApps: true)
            let alert = NSAlert()
            alert.alertStyle = .warning
            alert.messageText = "重启进入 Win11 (Slot A)？"
            alert.informativeText = "将按 SM8650 规范切换 UFS LUN 4 GPT 活跃槽位并设置 bBootLunEn=1，然后立即重启进入 Slot A（Windows 11）。Slot B macOS 数据不会受影响。"
            alert.addButton(withTitle: "重启进入 Win11")
            alert.addButton(withTitle: "取消")
            guard alert.runModal() == .alertFirstButtonReturn else { return }

            let reqPath = "/Users/Shared/tb710fu_controls/switch_win11.req"
            do {
                try "1\n".write(toFile: reqPath, atomically: true, encoding: .utf8)
            } catch {
                let errAlert = NSAlert()
                errAlert.alertStyle = .critical
                errAlert.messageText = "无法写入切槽请求"
                errAlert.informativeText = error.localizedDescription
                errAlert.runModal()
            }
        }
    }

    private func fmtRate(_ kbps: Double) -> String {
        if kbps >= 1024 { return String(format: "%.1fM", kbps / 1024.0) }
        return String(format: "%.0fK", kbps)
    }
}
