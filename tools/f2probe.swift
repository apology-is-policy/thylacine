// What macOS says of the app in front and of its menu bar. Only on GitHub's Macs.
import AppKit
guard ProcessInfo.processInfo.environment["GITHUB_ACTIONS"] == "true" else { exit(77) }
RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.3))
let ws = NSWorkspace.shared, f = ws.frontmostApplication, m = ws.menuBarOwningApplication
print("front \(f?.localizedName ?? "?") active \(f?.isActive ?? false) launched \(f?.isFinishedLaunching ?? false) policy \(f?.activationPolicy.rawValue ?? -1); the bar is \(m?.localizedName ?? "?")'s pid \(m?.processIdentifier ?? 0) of \(f?.processIdentifier ?? 0)")
func attr(_ e: AXUIElement, _ a: String) -> CFTypeRef? { var v: CFTypeRef?; return AXUIElementCopyAttributeValue(e, a as CFString, &v) == .success ? v : nil }
if let f = f, AXIsProcessTrusted() {
    let e = AXUIElementCreateApplication(f.processIdentifier); let bar = attr(e, "AXMenuBar")
    let kids = bar.flatMap { attr($0 as! AXUIElement, "AXChildren") as? [AXUIElement] } ?? []
    let names = kids.map { "\(attr($0, "AXTitle") as? String ?? "?")\((attr($0, "AXSelected") as? Bool ?? false) ? "*" : "")" }
    let el = attr(e, "AXFocusedUIElement"); print("menus \(names.joined(separator: ",")); focus \(el.flatMap { attr($0 as! AXUIElement, "AXRole") as? String } ?? "none"); frontmost \(attr(e, "AXFrontmost") as? Bool ?? false)")
} else { print("no right to ask") }
let all = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
print("windows " + all.map { "\($0[kCGWindowOwnerName as String] ?? "?")/\($0[kCGWindowName as String] ?? ""):\($0[kCGWindowLayer as String] ?? 0)" }.joined(separator: " | "))
