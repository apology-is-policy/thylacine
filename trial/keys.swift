// What of a Command chord reaches a window's view, and what macOS keeps. keys <plain|first|options>
// THROWAWAY, for a Mac that is nobody's: it presses Shift-Command-Q.
import AppKit
let mode = CommandLine.arguments[1]
var seen: [String] = []
func note(_ s: String) { seen.append(s) }
class V: NSView {
    override var acceptsFirstResponder: Bool { true }
    override func performKeyEquivalent(with e: NSEvent) -> Bool {
        note("equivalent"); return mode == "plain" ? false : e.type == .keyDown && !(e.charactersIgnoringModifiers == "q")
    }
    override func keyDown(with e: NSEvent) { note("keyDown") }
    override func keyUp(with e: NSEvent) { note("keyUp") }
}
class App: NSApplication {
    override func sendEvent(_ e: NSEvent) { if e.type == .keyDown { note("app") }; super.sendEvent(e) }
    override func terminate(_ s: Any?) { note("TERMINATE") }
    override func hide(_ s: Any?) { note("HIDE") }
}
let app = App.shared
app.setActivationPolicy(.regular)
let bar = NSMenu(), top = NSMenuItem(), sub = NSMenu(title: "Trial")
sub.addItem(NSMenuItem(title: "Quit", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")); top.submenu = sub; bar.addItem(top); app.mainMenu = bar
let w = NSWindow(contentRect: NSRect(x: 100, y: 200, width: 600, height: 400), styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
let v = V(); w.contentView = v; w.makeKeyAndOrderFront(nil); w.makeFirstResponder(v); app.activate(ignoringOtherApps: true)
let S = CGEventFlags.maskShift, C = CGEventFlags.maskCommand, L = CGEventFlags.maskControl, O = CGEventFlags.maskAlternate
var all: [(String, CGKeyCode, CGEventFlags)] = [("plain a", 0, [])]
for (n, k) in [("h", 4), ("n", 0x2d), ("v", 9), ("s", 1), ("f", 3), ("e", 0xe), ("t", 0x11), ("k", 0x28), ("/", 0x2c), ("c", 8), ("x", 7), ("a", 0), ("w", 0xd), ("m", 0x2e), (",", 0x2b), ("`", 0x32), ("p", 0x23),
    ("1", 0x12), ("3", 0x14), ("9", 0x19), ("0", 0x1d), ("-", 0x1b), ("=", 0x18), ("left", 0x7b), ("right", 0x7c), ("down", 0x7d), ("up", 0x7e), ("q", 0xc)] { all.append(("cmd " + n, CGKeyCode(k), C)) }
for (n, k) in [("t", 0x11), ("/", 0x2c), ("1", 0x12), ("2", 0x13), ("6", 0x16), ("left", 0x7b), ("up", 0x7e), ("v", 9), ("c", 8)] { all.append(("cmd shift " + n, CGKeyCode(k), [C, S])) }
for (n, k) in [("h", 4), ("v", 9), ("left", 0x7b)] { all.append(("ctrl opt " + n, CGKeyCode(k), [L, O])) }
for (n, k) in [("h", 4), ("n", 0x2d), ("v", 9), ("tab", 0x30), ("left", 0x7b), ("1", 0x12)] { all.append(("opt " + n, CGKeyCode(k), O)) }
all.append(("cmd shift 3", 0x14, [C, S])); all.append(("cmd shift 4", 0x15, [C, S])); all.append(("cmd shift 5", 0x17, [C, S]))
all.append(("cmd tab", 0x30, C)); all.append(("cmd shift tab", 0x30, [C, S])); all.append(("cmd space", 0x31, C)); all.append(("ctrl cmd q", 0, [])); all.removeLast(); all.append(("cmd shift q", 0xc, [C, S]))
func owners() -> Set<String> {
    let l = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
    return Set(l.map { ($0[kCGWindowOwnerName as String] as? String ?? "?") + ":" + String($0[kCGWindowLayer as String] as? Int ?? 0) })
}
func press(_ k: CGKeyCode, _ f: CGEventFlags) {
    let src = CGEventSource(stateID: .hidSystemState)
    let mods: [(CGEventFlags, CGKeyCode)] = [(C, 0x37), (S, 0x38), (L, 0x3b), (O, 0x3a)]
    var have: CGEventFlags = []
    for (m, c) in mods where f.contains(m) { have.insert(m); let e = CGEvent(keyboardEventSource: src, virtualKey: c, keyDown: true)!; e.flags = have; e.post(tap: .cghidEventTap); usleep(15000) }
    for d in [true, false] { let e = CGEvent(keyboardEventSource: src, virtualKey: k, keyDown: d)!; e.flags = f; e.post(tap: .cghidEventTap); usleep(25000) }
    for (m, c) in mods.reversed() where f.contains(m) { have.remove(m); let e = CGEvent(keyboardEventSource: src, virtualKey: c, keyDown: false)!; e.flags = have; e.post(tap: .cghidEventTap); usleep(15000) }
}
print("mode \(mode) macOS \(ProcessInfo.processInfo.operatingSystemVersionString) trusted \(AXIsProcessTrusted()) may post \(CGPreflightPostEventAccess())"); setvbuf(stdout, nil, _IOLBF, 0)
Thread.detachNewThread {
    sleep(3)
    DispatchQueue.main.sync { if mode == "options" { app.presentationOptions = [.hideDock, .disableProcessSwitching, .disableHideApplication, .disableForceQuit, .disableSessionTermination] }; app.activate(ignoringOtherApps: true); w.makeKeyAndOrderFront(nil) }
    sleep(1)
    DispatchQueue.main.sync { print("active \(app.isActive) key \(w.isKeyWindow) options \(app.presentationOptions.rawValue)") }
    let calm = owners()
    for (name, k, f) in all {
        DispatchQueue.main.sync { seen = [] }
        press(k, f); usleep(name.hasSuffix("shift q") ? 2500000 : 500000)
        let new = owners().subtracting(calm).sorted().joined(separator: " ")
        DispatchQueue.main.sync {
            let front = NSWorkspace.shared.frontmostApplication?.localizedName ?? "?"
            print("\(name.padding(toLength: 16, withPad: " ", startingAt: 0)) \(seen.isEmpty ? "NOTHING" : seen.joined(separator: " "))\(app.isActive ? "" : " | front: \(front)")\(new.isEmpty ? "" : " | new windows: \(new)")")
        }
        if !new.isEmpty || !DispatchQueue.main.sync(execute: { app.isActive }) {
            press(0x35, []); usleep(400000)
            DispatchQueue.main.sync { app.unhide(nil); app.activate(ignoringOtherApps: true); w.makeKeyAndOrderFront(nil) }; usleep(400000)
        }
    }
    print("END"); exit(0)
}
app.run()
