// What of a Command chord reaches a window's view, and what macOS keeps, for an app that nobody has given any right.
// keys app <send|cgs|push|hot> <log>: the window. keys press <log>: the hand, whose shell may post events.
// THROWAWAY, for a Mac that is nobody's: it presses Shift-Command-Q.
import AppKit
import Carbon
let role = CommandLine.arguments[1], mode = role == "app" ? CommandLine.arguments[2] : "", path = CommandLine.arguments.last!
let log = open(path, O_WRONLY | O_APPEND | O_CREAT, 0o644)
func note(_ s: String) { _ = (s + " ").withCString { write(log, $0, strlen($0)) } }
class V: NSView {
    override var acceptsFirstResponder: Bool { true }
    override func performKeyEquivalent(with e: NSEvent) -> Bool {
        note("equivalent"); return mode == "plain" ? false : e.type == .keyDown && !(e.charactersIgnoringModifiers == "q")
    }
    override func keyDown(with e: NSEvent) { note("keyDown") }
    override func keyUp(with e: NSEvent) { note("keyUp") }
}
class App: NSApplication {
    override func sendEvent(_ e: NSEvent) {
        if e.type == .keyDown {
            note("app")
            // the app takes the key before AppKit has it
            if mode != "plain" && e.modifierFlags.contains(.command) { note("taken"); return }
        }
        super.sendEvent(e)
    }
    override func terminate(_ s: Any?) { note("TERMINATE") }
    override func hide(_ s: Any?) { note("HIDE") }
}

func window() {
    let app = App.shared
    app.setActivationPolicy(.regular)
    let bar = NSMenu(), top = NSMenuItem(), sub = NSMenu(title: "Trial")
    sub.addItem(NSMenuItem(title: "Quit", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")); top.submenu = sub; bar.addItem(top); app.mainMenu = bar
    let w = NSWindow(contentRect: NSRect(x: 100, y: 200, width: 600, height: 400), styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
    let v = V(); w.contentView = v; w.makeKeyAndOrderFront(nil); w.makeFirstResponder(v); app.activate(ignoringOtherApps: true)
    DispatchQueue.main.asyncAfter(deadline: .now() + 2) {
        if mode == "options" { app.presentationOptions = [.hideDock, .disableProcessSwitching, .disableHideApplication, .disableForceQuit, .disableSessionTermination] }
        if mode == "cgs" {
            typealias Connection = @convention(c) () -> Int32; typealias Set = @convention(c) (Int32, Int32) -> Int32
            let all = UnsafeMutableRawPointer(bitPattern: -2)
            if let c = dlsym(all, "_CGSDefaultConnection"), let f = dlsym(all, "CGSSetGlobalHotKeyOperatingMode") {
                note("cgs answers \(unsafeBitCast(f, to: Set.self)(unsafeBitCast(c, to: Connection.self)(), 1))")
            } else { note("no cgs") }
        }
        if mode == "hot" {
            // Carbon's own hot keys, which need no right: what macOS has for itself, asked for while the window has the keys
            var spec = EventTypeSpec(eventClass: OSType(kEventClassKeyboard), eventKind: UInt32(kEventHotKeyPressed))
            InstallEventHandler(GetApplicationEventTarget(), { _, ev, _ in
                var id = EventHotKeyID()
                GetEventParameter(ev, EventParamName(kEventParamDirectObject), EventParamType(typeEventHotKeyID), nil, MemoryLayout<EventHotKeyID>.size, nil, &id)
                note("HOTKEY \(id.id)"); return noErr
            }, 1, &spec, nil, nil)
            for (n, k, m) in [(1, 0x30, cmdKey), (2, 0x30, cmdKey | shiftKey), (3, 0x14, cmdKey | shiftKey), (4, 0x15, cmdKey | shiftKey), (5, 0x17, cmdKey | shiftKey), (6, 0x31, cmdKey)] {
                var ref: EventHotKeyRef?
                let r = RegisterEventHotKey(UInt32(k), UInt32(m), EventHotKeyID(signature: 0x54485941, id: UInt32(n)), GetApplicationEventTarget(), OptionBits(kEventHotKeyExclusive), &ref)
                note("hot \(n): \(r)")
            }
        }
        if mode == "push" { note("push \(PushSymbolicHotKeyMode(OptionBits(kHIHotKeyModeAllDisabled)) != nil)") }
        note("mode \(mode) trusted \(AXIsProcessTrusted()) may post \(CGPreflightPostEventAccess()) may listen \(CGPreflightListenEventAccess()) active \(app.isActive) key \(w.isKeyWindow)\n")
    }
    app.run()
}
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

// With macOS's hot keys off: what of macOS's still works, and who has them when another app is in front, and when ours was killed.
func after() {
    let us = { NSRunningApplication.runningApplications(withBundleIdentifier: "org.example.trial").first }
    var calm = owners()
    func one(_ name: String, _ k: CGKeyCode, _ f: CGEventFlags) {
        note("\n" + name.padding(toLength: 34, withPad: " ", startingAt: 0)); press(k, f); RunLoop.main.run(until: Date(timeIntervalSinceNow: 2))
        note("| front: \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?") | new windows: \(owners().subtracting(calm).sorted().joined(separator: " "))")
        press(0x35, []); RunLoop.main.run(until: Date(timeIntervalSinceNow: 1))
    }
    one("ours in front: cmd space", 0x31, C); one("ours in front: ctrl up", 0x7e, L); one("ours in front: opt cmd esc", 0x35, [O, C])
    NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.finder").first?.activate(options: [.activateIgnoringOtherApps]); RunLoop.main.run(until: Date(timeIntervalSinceNow: 1)); calm = owners()
    one("Finder in front: cmd space", 0x31, C); one("Finder in front: opt cmd esc", 0x35, [O, C])
    if let p = us()?.processIdentifier { kill(p, SIGKILL) }; RunLoop.main.run(until: Date(timeIntervalSinceNow: 1)); calm = owners()
    one("ours killed: cmd space", 0x31, C); one("ours killed: opt cmd esc", 0x35, [O, C])
    note("\nEND\n")
}

// The real app in front, and four keys. Escape after each: Log Out's question is cancelled by it.
func few() {
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 1)); let calm = owners()
    note("front at first: \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?")")
    for (n, k, f) in [("a", 0, []), ("cmd h", 4, C), ("cmd `", 0x32, C), ("cmd shift q", 0xc, [C, S])] as [(String, CGKeyCode, CGEventFlags)] {
        press(k, f); RunLoop.main.run(until: Date(timeIntervalSinceNow: 2.5))
        let new = owners().subtracting(calm).sorted().joined(separator: " ")
        note("\n" + n.padding(toLength: 14, withPad: " ", startingAt: 0) + "| front: \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?") | new windows: \(new)")
        if new.contains("loginwindow") { press(0x35, []); RunLoop.main.run(until: Date(timeIntervalSinceNow: 1.5)) }
    }
    note("\nEND\n")
}

func hand() {
    let us = { NSRunningApplication.runningApplications(withBundleIdentifier: "org.example.trial").first }
    let calm = owners()
    for (name, k, f) in all {
        note("\n" + name.padding(toLength: 16, withPad: " ", startingAt: 0)); press(k, f); RunLoop.main.run(until: Date(timeIntervalSinceNow: name.hasSuffix("shift q") ? 2.5 : 0.4))
        let new = owners().subtracting(calm).sorted().joined(separator: " "), front = NSWorkspace.shared.frontmostApplication
        let ours = front?.bundleIdentifier == "org.example.trial"
        if !ours { note("| front: \(front?.localizedName ?? "?")") }
        if !new.isEmpty { note("| new windows: \(new)") }
        if !new.isEmpty || !ours { press(0x35, []); usleep(400000); us()?.unhide(); us()?.activate(options: [.activateAllWindows, .activateIgnoringOtherApps]); RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.6)) }
    }
    note("\nEND\n")
}
if role == "app" { window() } else if role == "after" { after() } else if role == "few" { few() } else { hand() }
