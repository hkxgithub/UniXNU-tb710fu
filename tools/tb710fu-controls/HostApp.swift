import AppKit
import Combine
import Foundation
import SwiftUI
import WidgetKit

final class TB710FUControlsModel: ObservableObject {
    private let rotPath = "/Users/Shared/tb710fu_controls/autorotate"
    private let alsPath = "/Users/Shared/tb710fu_controls/autobrightness"
    private let alsReqPath = "/Users/Shared/tb710fu_controls/autobrightness.req"
    private let torchPath = "/Users/Shared/tb710fu_controls/torch"
    private let torchReqPath = "/Users/Shared/tb710fu_controls/torch.req"
    private let dtwPath = "/Users/Shared/tb710fu_controls/dtw"
    private let dtwReqPath = "/Users/Shared/tb710fu_controls/dtw.req"
    private let penPath = "/Users/Shared/tb710fu_controls/pen"
    private let penReqPath = "/Users/Shared/tb710fu_controls/pen.req"
    private let noSleepPath = "/Users/Shared/tb710fu_controls/nosleep"
    private let noSleepReqPath = "/Users/Shared/tb710fu_controls/nosleep.req"
    private let notifyName = "com.tb710fu.controls.changed" as CFString

    @Published var autoBrightness: Bool = true
    @Published var autoRotate: Bool = false
    @Published var torchOn: Bool = false
    @Published var doubleTapWake: Bool = true
    @Published var penEnabled: Bool = true
    @Published var batteryKeepAwake: Bool = false

    private var timer: Timer?

    init() {
        refresh()
        timer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            self?.refresh()
        }
    }

    private func readFlag(_ path: String, defaultValue: Bool) -> Bool {
        guard let s = try? String(contentsOfFile: path, encoding: .utf8) else { return defaultValue }
        return s.trimmingCharacters(in: .whitespacesAndNewlines) == "1"
    }

    private func writeFlag(_ path: String, _ value: Bool) {
        let content = value ? "1\n" : "0\n"
        try? content.write(toFile: path, atomically: true, encoding: .utf8)
        CFNotificationCenterPostNotification(
            CFNotificationCenterGetDarwinNotifyCenter(),
            CFNotificationName(notifyName),
            nil, nil, true
        )
    }

    func refresh() {
        let als = readFlag(alsPath, defaultValue: true)
        let rot = readFlag(rotPath, defaultValue: false)
        let torch = readFlag(torchPath, defaultValue: false)
        let dtw = readFlag(dtwPath, defaultValue: true)
        let pen = readFlag(penPath, defaultValue: true)
        let noSleep = readFlag(noSleepPath, defaultValue: false)
        if als != autoBrightness { autoBrightness = als }
        if rot != autoRotate { autoRotate = rot }
        if torch != torchOn {
            torchOn = torch
            ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.torch")
        }
        if dtw != doubleTapWake {
            doubleTapWake = dtw
            ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.doubletapwake")
        }
        if pen != penEnabled {
            penEnabled = pen
            ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.pen")
        }
        if noSleep != batteryKeepAwake {
            batteryKeepAwake = noSleep
            ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.nosleep")
        }
    }

    func setAutoBrightness(_ value: Bool) {
        autoBrightness = value
        writeFlag(alsPath, value)
        writeFlag(alsReqPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.autobrightness")
    }

    func setAutoRotate(_ value: Bool) {
        autoRotate = value
        writeFlag(rotPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.autorotate")
    }

    func setTorch(_ value: Bool) {
        torchOn = value
        writeFlag(torchPath, value)
        writeFlag(torchReqPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.torch")
    }

    func setDoubleTapWake(_ value: Bool) {
        doubleTapWake = value
        writeFlag(dtwPath, value)
        writeFlag(dtwReqPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.doubletapwake")
    }

    func setPenEnabled(_ value: Bool) {
        penEnabled = value
        writeFlag(penPath, value)
        writeFlag(penReqPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.pen")
    }

    func setBatteryKeepAwake(_ value: Bool) {
        batteryKeepAwake = value
        writeFlag(noSleepPath, value)
        writeFlag(noSleepReqPath, value)
        ControlCenter.shared.reloadControls(ofKind: "com.tb710fu.controls.nosleep")
    }

    func confirmAndSwitchToWin11() {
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
}

@main
struct TB710FUControlsApp: App {
    @StateObject private var model = TB710FUControlsModel()

    var body: some Scene {
        MenuBarExtra("TB710FU 控制", systemImage: model.autoRotate ? "ipad.landscape" : "sun.max.fill") {
            Toggle("自动亮度", isOn: Binding(
                get: { model.autoBrightness },
                set: { model.setAutoBrightness($0) }
            ))
            Toggle("自动旋转", isOn: Binding(
                get: { model.autoRotate },
                set: { model.setAutoRotate($0) }
            ))
            Toggle("手电筒", isOn: Binding(
                get: { model.torchOn },
                set: { model.setTorch($0) }
            ))
            Toggle("双击亮屏", isOn: Binding(
                get: { model.doubleTapWake },
                set: { model.setDoubleTapWake($0) }
            ))
            Toggle("手写笔", isOn: Binding(
                get: { model.penEnabled },
                set: { model.setPenEnabled($0) }
            ))
            Toggle("电池防休眠", isOn: Binding(
                get: { model.batteryKeepAwake },
                set: { model.setBatteryKeepAwake($0) }
            ))
            Divider()
            Button("重启进入 Win11 (Slot A)") {
                model.confirmAndSwitchToWin11()
            }
            Divider()
            Button("刷新状态") {
                model.refresh()
                ControlCenter.shared.reloadAllControls()
            }
            Button("退出") {
                NSApplication.shared.terminate(nil)
            }
        }
    }
}
