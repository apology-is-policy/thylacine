// The windows on the screen: whose, and how high. Log Out's question is loginwindow's at 1000.
import AppKit
let l = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] ?? []
for w in l { print(w[kCGWindowOwnerName as String] as? String ?? "?", w[kCGWindowLayer as String] as? Int ?? 0) }
print("front:", NSWorkspace.shared.frontmostApplication?.localizedName ?? "?")
