// realkeys <key>[+command][+shift]...: presses each chord as a person's fingers do, for whatever app is in front,
// and prints it with the app in front afterwards and the owners of the windows that came up. A window of
// loginwindow's, which is Log Out's question, gets an Escape.
// Only for a Mac that is nobody's: headless.sh has it press Shift-Command-Q, which logs a person out.
import AppKit

guard ProcessInfo.processInfo.environment["GITHUB_ACTIONS"] == "true" else {
    print("realkeys: not on a Mac that may be somebody's"); exit(77)
}
let keys: [String: CGKeyCode] = ["a": 0, "h": 4, "q": 0xc, "`": 0x32, "escape": 0x35]
let modifiers: [(name: String, flag: CGEventFlags, key: CGKeyCode)] = [("command", .maskCommand, 0x37), ("shift", .maskShift, 0x38)]

func rest(_ s: Double) { RunLoop.main.run(until: Date(timeIntervalSinceNow: s)) }

func windows() -> Set<String> {
    let all = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
    return Set(all.map { "\($0[kCGWindowOwnerName as String] ?? "?"):\($0[kCGWindowLayer as String] ?? 0)" })
}

func press(_ key: CGKeyCode, with held: [String]) {
    let source = CGEventSource(stateID: .hidSystemState)
    var flags: CGEventFlags = []
    func post(_ k: CGKeyCode, _ down: Bool) {
        let ev = CGEvent(keyboardEventSource: source, virtualKey: k, keyDown: down)!
        ev.flags = flags
        ev.post(tap: .cghidEventTap)
        usleep(20000)
    }
    let mods = modifiers.filter { held.contains($0.name) }
    for m in mods { flags.insert(m.flag); post(m.key, true) }
    post(key, true)
    post(key, false)
    for m in mods.reversed() { flags.remove(m.flag); post(m.key, false) }
}

rest(1)
let before = windows()
for chord in CommandLine.arguments.dropFirst() {
    let parts = chord.split(separator: "+").map(String.init)
    guard let key = keys[parts[0]], parts.dropFirst().allSatisfy({ p in modifiers.contains { $0.name == p } }) else {
        print("realkeys: no such chord: \(chord)"); exit(2)
    }
    press(key, with: Array(parts.dropFirst()))
    rest(2.5)
    let new = windows().subtracting(before).sorted()
    print("\(chord): front \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?"), new windows \(new.joined(separator: " "))")
    if new.contains(where: { $0.hasPrefix("loginwindow:") }) { press(keys["escape"]!, with: []); rest(1.5) }
}
