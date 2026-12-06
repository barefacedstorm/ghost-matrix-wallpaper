import Cocoa
import WebKit

class DesktopWallpaperDelegate: NSObject, NSApplicationDelegate {
    var windows: [NSWindow] = []

    func applicationDidFinishLaunching(_ notification: Notification) {
        let htmlURL = resolveHTMLURL()
        for screen in NSScreen.screens {
            let win = NSWindow(
                contentRect: screen.frame,
                styleMask: [.borderless],
                backing: .buffered,
                defer: false,
                screen: screen
            )
            win.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.desktopWindow)))
            win.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle]
            win.isOpaque = true
            win.backgroundColor = NSColor(red: 0.02, green: 0.004, blue: 0.05, alpha: 1.0)
            win.ignoresMouseEvents = true

            let webView = WKWebView(frame: screen.frame)
            webView.setValue(false, forKey: "drawsBackground")
            webView.loadFileURL(htmlURL, allowingReadAccessTo: htmlURL.deletingLastPathComponent())
            win.contentView = webView
            win.orderFrontRegardless()
            windows.append(win)
        }
    }

    private func resolveHTMLURL() -> URL {
        if let resURL = Bundle.main.url(forResource: "index", withExtension: "html") {
            return resURL
        }
        let exeDir = URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent()
        let sibling = exeDir.appendingPathComponent("../web/index.html").standardized
        if FileManager.default.fileExists(atPath: sibling.path) {
            return sibling
        }
        return URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
            .appendingPathComponent("web/index.html")
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let delegate = DesktopWallpaperDelegate()
app.delegate = delegate
app.run()
