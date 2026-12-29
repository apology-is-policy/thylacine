// menukeys <attempts>: Control-F2, Right, Down as a person's fingers do, and whether a menu is open then; Escape twice. One line for each attempt. Only on GitHub's Macs.
import AppKit
guard ProcessInfo.processInfo.environment["GITHUB_ACTIONS"] == "true" else { print("not here"); exit(77) }
func rest(_ s: Double) { RunLoop.main.run(until: Date(timeIntervalSinceNow: s)) }
func menus() -> Bool {
    let all = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
    return all.contains { ($0[kCGWindowLayer as String] as? Int) == 101 }
}
let source = CGEventSource(stateID: .hidSystemState)
func post(_ k: CGKeyCode, _ down: Bool, _ f: CGEventFlags) {
    let ev = CGEvent(keyboardEventSource: source, virtualKey: k, keyDown: down)!; ev.flags = f; ev.post(tap: .cghidEventTap); usleep(20000)
}
func focused() -> String {
    guard AXIsProcessTrusted(), let app = NSWorkspace.shared.frontmostApplication else { return "untrusted" }
    var v: CFTypeRef?; let e = AXUIElementCreateApplication(app.processIdentifier)
    guard AXUIElementCopyAttributeValue(e, "AXFocusedUIElement" as CFString, &v) == .success, let el = v else { return "none" }
    var r: CFTypeRef?; AXUIElementCopyAttributeValue(el as! AXUIElement, "AXRole" as CFString, &r); return r as? String ?? "?"
}
let arrow: CGEventFlags = [.maskSecondaryFn, .maskNumericPad]
rest(1)
for n in 1...Int(CommandLine.arguments[1])! {
    let before = menus()
    post(0x3b, true, .maskControl); post(0x78, true, [.maskControl, .maskSecondaryFn]); post(0x78, false, [.maskControl, .maskSecondaryFn]); post(0x3b, false, [])
    rest(1.5); let at = focused()
    post(0x7c, true, arrow); post(0x7c, false, arrow); rest(0.5)
    post(0x7d, true, arrow); post(0x7d, false, arrow); rest(1.0)
    let open = menus()
    print("attempt \(n) front \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?") before \(before) focus \(at) \(open ? "OPEN" : "NOT-OPEN")")
    fflush(stdout)
    for _ in 0..<2 { post(0x35, true, []); post(0x35, false, []); rest(0.6) }
}
