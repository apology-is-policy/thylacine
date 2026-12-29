// realkeys <key>[+command][+shift][+control][*<n>]...: presses each chord as a person's fingers do, for whatever app
// is in front, held for n repeats if that is said, and prints it with the app in front afterwards and the owners and
// layers of the windows that came up. A window of loginwindow's, which is Log Out's question, gets an Escape.
// Only for a Mac that is nobody's: headless.sh has it press Shift-Command-Q, which logs a person out.
import AppKit

guard ProcessInfo.processInfo.environment["GITHUB_ACTIONS"] == "true" else {
    print("realkeys: not on a Mac that may be somebody's"); exit(77)
}
let keys: [String: CGKeyCode] = ["a": 0, "h": 4, "q": 0xc, "j": 0x26, "`": 0x32, "escape": 0x35, "tab": 0x30, "space": 0x31, "4": 0x15, "f2": 0x78, "right": 0x7c, "down": 0x7d, "up": 0x7e]
let modifiers: [(name: String, flag: CGEventFlags, key: CGKeyCode)] = [
    ("command", .maskCommand, 0x37), ("shift", .maskShift, 0x38), ("control", .maskControl, 0x3b),
]
// What a keyboard says with these beside the modifiers; macOS's own shortcuts are matched with it.
let own: [String: CGEventFlags] = ["f2": .maskSecondaryFn, "right": [.maskSecondaryFn, .maskNumericPad], "down": [.maskSecondaryFn, .maskNumericPad], "up": [.maskSecondaryFn, .maskNumericPad]]

func rest(_ s: Double) { RunLoop.main.run(until: Date(timeIntervalSinceNow: s)) }

func windows() -> Set<String> {
    let all = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
    return Set(all.map { "\($0[kCGWindowOwnerName as String] ?? "?"):\($0[kCGWindowLayer as String] ?? 0)" })
}

func press(_ name: String, with held: [String] = [], repeats: Int = 0) {
    let source = CGEventSource(stateID: .hidSystemState), key = keys[name]!
    var flags: CGEventFlags = []
    func post(_ k: CGKeyCode, _ down: Bool, again: Bool = false) {
        let ev = CGEvent(keyboardEventSource: source, virtualKey: k, keyDown: down)!
        ev.flags = k == key ? flags.union(own[name] ?? []) : flags
        ev.setIntegerValueField(.keyboardEventAutorepeat, value: again ? 1 : 0)
        ev.post(tap: .cghidEventTap)
        usleep(20000)
    }
    let mods = modifiers.filter { held.contains($0.name) }
    for m in mods { flags.insert(m.flag); post(m.key, true) }
    post(key, true)
    for _ in 0..<repeats { post(key, true, again: true) }
    post(key, false)
    for m in mods.reversed() { flags.remove(m.flag); post(m.key, false) }
}

rest(1)
let before = windows()
for chord in CommandLine.arguments.dropFirst() {
    let held = chord.split(separator: "*").map(String.init), parts = held[0].split(separator: "+").map(String.init)
    guard keys[parts[0]] != nil, parts.dropFirst().allSatisfy({ p in modifiers.contains { $0.name == p } }),
          let repeats = held.count == 1 ? 0 : Int(held[1]) else {
        print("realkeys: no such chord: \(chord)"); exit(2)
    }
    press(parts[0], with: Array(parts.dropFirst()), repeats: repeats)
    rest(2.5)
    let new = windows().subtracting(before).sorted()
    print("\(chord): front \(NSWorkspace.shared.frontmostApplication?.localizedName ?? "?"), new windows \(new.joined(separator: " "))")
    if new.contains(where: { $0.hasPrefix("loginwindow:") }) { press("escape"); rest(1.5) }
}
