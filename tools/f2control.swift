// The least that an app is: a window whose view takes keys, and a bar with two menus.
import AppKit
final class Keys: NSView { override var acceptsFirstResponder: Bool { true }; override func keyDown(with event: NSEvent) {} }
final class Delegate: NSObject, NSApplicationDelegate {
    var window: NSWindow!
    func applicationDidFinishLaunching(_ n: Notification) {
        window = NSWindow(contentRect: NSRect(x: 200, y: 200, width: 640, height: 480), styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
        window.title = "Control"; window.contentView = Keys(); window.makeFirstResponder(window.contentView); window.makeKeyAndOrderFront(nil); NSApp.activate()
    }
}
let app = NSApplication.shared, delegate = Delegate(), bar = NSMenu()
for (name, items) in [("Control", ["About", "Quit"]), ("View", ["Larger", "Smaller"])] {
    let top = NSMenuItem(), menu = NSMenu(title: name); for i in items { menu.addItem(withTitle: i, action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "") }
    top.submenu = menu; bar.addItem(top)
}
app.mainMenu = bar; app.delegate = delegate; app.setActivationPolicy(.regular); app.run()
