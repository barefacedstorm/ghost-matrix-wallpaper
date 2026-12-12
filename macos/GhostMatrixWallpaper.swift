import Cocoa
import WebKit
import CoreGraphics

private final class DisplayWall {
    let screenFrame: NSRect
    let cgBounds: CGRect
    let window: NSWindow
    let webView: WKWebView
    var isLoaded: Bool = false
    var isOccluded: Bool = false
    var effectivePaused: Bool = false

    init(screen: NSScreen, primaryHeight: CGFloat, htmlURL: URL, navDelegate: WKNavigationDelegate) {
        self.screenFrame = screen.frame
        self.cgBounds = CGRect(
            x: screen.frame.origin.x,
            y: primaryHeight - (screen.frame.origin.y + screen.frame.height),
            width: screen.frame.width,
            height: screen.frame.height
        )

        let win = NSWindow(
            contentRect: screen.frame,
            styleMask: [.borderless],
            backing: .buffered,
            defer: false,
            screen: screen
        )
        win.isReleasedWhenClosed = false
        win.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.desktopWindow)))
        win.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle]
        win.isOpaque = true
        win.hasShadow = false
        win.backgroundColor = NSColor(red: 0.016, green: 0.004, blue: 0.028, alpha: 1.0)
        win.ignoresMouseEvents = true

        let config = WKWebViewConfiguration()
        config.websiteDataStore = .nonPersistent()
        config.suppressesIncrementalRendering = false

        let wv = WKWebView(frame: NSRect(origin: .zero, size: screen.frame.size), configuration: config)
        wv.autoresizingMask = [.width, .height]
        wv.setValue(false, forKey: "drawsBackground")
        wv.navigationDelegate = navDelegate
        wv.loadFileURL(htmlURL, allowingReadAccessTo: htmlURL.deletingLastPathComponent())

        win.contentView = wv
        win.orderFrontRegardless()

        self.window = win
        self.webView = wv
    }

    func tearDown() {
        webView.navigationDelegate = nil
        webView.stopLoading()
        webView.loadHTMLString("", baseURL: nil)
        webView.removeFromSuperview()
        window.contentView = nil
        window.orderOut(nil)
        window.close()
    }
}

final class DesktopWallpaperDelegate: NSObject, NSApplicationDelegate, WKNavigationDelegate {
    private var walls: [DisplayWall] = []
    private var statusItem: NSStatusItem?
    private var statusHeaderItem: NSMenuItem?
    private var pauseMenuItem: NSMenuItem?
    private var occlusionTimer: Timer?
    private var screenRebuildWorkItem: DispatchWorkItem?

    private let defaults = UserDefaults.standard
    private var themePreset: Int = 0
    private var targetFps: Int = 45
    private var quality: Int = 1
    private var showCity: Bool = true
    private var showClouds: Bool = true
    private var enableReboot: Bool = true
    private var autoPauseFullscreen: Bool = true
    private var userPaused: Bool = false
    private var screenAsleep: Bool = false
    private var machineAsleep: Bool = false
    private var sessionInactive: Bool = false
    private var screenLocked: Bool = false
    private var lowPowerActive: Bool = false

    private var systemSuspended: Bool {
        screenAsleep || machineAsleep || sessionInactive || screenLocked
    }

    private func readLowPowerMode() -> Bool {
        if #available(macOS 12.0, *) {
            return ProcessInfo.processInfo.isLowPowerModeEnabled
        }
        return false
    }

    private let themeNames = [
        "Ghost Purple",
        "Classic Matrix Green",
        "Cyber Cyan",
        "Crimson Override",
        "Amber Terminal"
    ]
    private let fpsChoices = [30, 45, 60]
    private let qualityNames = ["Eco (Lowest Load)", "Balanced (Recommended)", "Full"]

    func applicationDidFinishLaunching(_ notification: Notification) {
        loadPreferences()
        lowPowerActive = readLowPowerMode()
        setupStatusBar()
        registerObservers()
        rebuildDisplays()
        startOcclusionMonitor()
    }

    func applicationWillTerminate(_ notification: Notification) {
        occlusionTimer?.invalidate()
        occlusionTimer = nil
        screenRebuildWorkItem?.cancel()
        NotificationCenter.default.removeObserver(self)
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        DistributedNotificationCenter.default().removeObserver(self)
        tearDownDisplays()
    }

    // MARK: - Preferences

    private func loadPreferences() {
        if defaults.object(forKey: "themePreset") != nil {
            themePreset = max(0, min(4, defaults.integer(forKey: "themePreset")))
        }
        if defaults.object(forKey: "targetFps") != nil {
            let f = defaults.integer(forKey: "targetFps")
            targetFps = fpsChoices.contains(f) ? f : 45
        }
        if defaults.object(forKey: "quality") != nil {
            quality = max(0, min(2, defaults.integer(forKey: "quality")))
        }
        if defaults.object(forKey: "showCity") != nil {
            showCity = defaults.bool(forKey: "showCity")
        }
        if defaults.object(forKey: "showClouds") != nil {
            showClouds = defaults.bool(forKey: "showClouds")
        }
        if defaults.object(forKey: "enableReboot") != nil {
            enableReboot = defaults.bool(forKey: "enableReboot")
        }
        if defaults.object(forKey: "autoPauseFullscreen") != nil {
            autoPauseFullscreen = defaults.bool(forKey: "autoPauseFullscreen")
        }
    }

    private func savePreferences() {
        defaults.set(themePreset, forKey: "themePreset")
        defaults.set(targetFps, forKey: "targetFps")
        defaults.set(quality, forKey: "quality")
        defaults.set(showCity, forKey: "showCity")
        defaults.set(showClouds, forKey: "showClouds")
        defaults.set(enableReboot, forKey: "enableReboot")
        defaults.set(autoPauseFullscreen, forKey: "autoPauseFullscreen")
    }

    // MARK: - Display Lifecycle (Leak-Free Teardown & Hotplug)

    private func tearDownDisplays() {
        for wall in walls {
            wall.tearDown()
        }
        walls.removeAll()
    }

    private func rebuildDisplays() {
        tearDownDisplays()
        let htmlURL = resolveHTMLURL()
        let screens = NSScreen.screens
        let primaryHeight = screens.first?.frame.height ?? 1080
        for screen in screens {
            let wall = DisplayWall(
                screen: screen,
                primaryHeight: primaryHeight,
                htmlURL: htmlURL,
                navDelegate: self
            )
            walls.append(wall)
        }
        refreshStatusText()
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        guard let wall = walls.first(where: { $0.webView === webView }) else { return }
        wall.isLoaded = true
        applyAllSettings(to: wall)
    }

    func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
        // Recover cleanly if macOS jetsams the WebContent process under memory pressure
        let htmlURL = resolveHTMLURL()
        webView.loadFileURL(htmlURL, allowingReadAccessTo: htmlURL.deletingLastPathComponent())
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

    // MARK: - Engine Sync

    private var effectiveFps: Int {
        lowPowerActive ? min(targetFps, 30) : targetFps
    }

    private var effectiveQuality: Int {
        lowPowerActive ? 0 : quality
    }

    private func applyAllSettings(to wall: DisplayWall) {
        guard wall.isLoaded else { return }
        let paused = userPaused || systemSuspended || (autoPauseFullscreen && wall.isOccluded)
        wall.effectivePaused = paused
        let js = """
        (function(){
          var a = window.ghostMatrixAPI;
          if (!a) return;
          a.setTheme(\(themePreset));
          a.setFps(\(effectiveFps));
          a.setQuality(\(effectiveQuality));
          a.setCity(\(showCity ? "true" : "false"));
          a.setClouds(\(showClouds ? "true" : "false"));
          a.setReboot(\(enableReboot ? "true" : "false"));
          a.setPaused(\(paused ? "true" : "false"));
        })();
        """
        wall.webView.evaluateJavaScript(js, completionHandler: nil)
    }

    private func syncAllWalls() {
        for wall in walls {
            applyAllSettings(to: wall)
        }
        refreshStatusText()
    }

    private func syncPauseState() {
        for wall in walls where wall.isLoaded {
            let shouldPause = userPaused || systemSuspended || (autoPauseFullscreen && wall.isOccluded)
            if wall.effectivePaused != shouldPause {
                wall.effectivePaused = shouldPause
                wall.webView.evaluateJavaScript(
                    "window.ghostMatrixAPI && window.ghostMatrixAPI.setPaused(\(shouldPause ? "true" : "false"));",
                    completionHandler: nil
                )
            }
        }
        refreshStatusText()
    }

    // MARK: - Power, Sleep, Lock & Display Hotplug Observers

    private func registerObservers() {
        let nc = NotificationCenter.default
        let wnc = NSWorkspace.shared.notificationCenter
        let dnc = DistributedNotificationCenter.default()

        nc.addObserver(self, selector: #selector(handleScreensChanged), name: NSApplication.didChangeScreenParametersNotification, object: nil)
        if #available(macOS 12.0, *) {
            nc.addObserver(self, selector: #selector(handlePowerStateChanged), name: .NSProcessInfoPowerStateDidChange, object: nil)
        }

        wnc.addObserver(self, selector: #selector(handleScreenSleep), name: NSWorkspace.screensDidSleepNotification, object: nil)
        wnc.addObserver(self, selector: #selector(handleMachineSleep), name: NSWorkspace.willSleepNotification, object: nil)
        wnc.addObserver(self, selector: #selector(handleSessionResign), name: NSWorkspace.sessionDidResignActiveNotification, object: nil)

        wnc.addObserver(self, selector: #selector(handleScreenWake), name: NSWorkspace.screensDidWakeNotification, object: nil)
        wnc.addObserver(self, selector: #selector(handleMachineWake), name: NSWorkspace.didWakeNotification, object: nil)
        wnc.addObserver(self, selector: #selector(handleSessionActive), name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)

        dnc.addObserver(self, selector: #selector(handleScreenLock), name: NSNotification.Name("com.apple.screenIsLocked"), object: nil)
        dnc.addObserver(self, selector: #selector(handleScreenUnlock), name: NSNotification.Name("com.apple.screenIsUnlocked"), object: nil)
    }

    @objc private func handleScreensChanged() {
        screenRebuildWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.rebuildDisplays()
        }
        screenRebuildWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
    }

    @objc private func handlePowerStateChanged() {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            self.lowPowerActive = self.readLowPowerMode()
            self.syncAllWalls()
        }
    }

    @objc private func handleScreenSleep() {
        DispatchQueue.main.async { [weak self] in self?.screenAsleep = true; self?.syncPauseState() }
    }
    @objc private func handleScreenWake() {
        DispatchQueue.main.async { [weak self] in self?.screenAsleep = false; self?.syncPauseState() }
    }
    @objc private func handleMachineSleep() {
        DispatchQueue.main.async { [weak self] in self?.machineAsleep = true; self?.syncPauseState() }
    }
    @objc private func handleMachineWake() {
        DispatchQueue.main.async { [weak self] in self?.machineAsleep = false; self?.syncPauseState() }
    }
    @objc private func handleSessionResign() {
        DispatchQueue.main.async { [weak self] in self?.sessionInactive = true; self?.syncPauseState() }
    }
    @objc private func handleSessionActive() {
        DispatchQueue.main.async { [weak self] in self?.sessionInactive = false; self?.syncPauseState() }
    }
    @objc private func handleScreenLock() {
        DispatchQueue.main.async { [weak self] in self?.screenLocked = true; self?.syncPauseState() }
    }
    @objc private func handleScreenUnlock() {
        DispatchQueue.main.async { [weak self] in self?.screenLocked = false; self?.syncPauseState() }
    }

    // MARK: - Fullscreen Occlusion Auto-Pause (0% GPU/CPU when covered)

    private func startOcclusionMonitor() {
        occlusionTimer?.invalidate()
        occlusionTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            self?.checkFullscreenOcclusion()
        }
        occlusionTimer?.tolerance = 0.5
    }

    private func checkFullscreenOcclusion() {
        guard autoPauseFullscreen && !userPaused && !systemSuspended && !walls.isEmpty else {
            return
        }
        guard let infoList = CGWindowListCopyWindowInfo(
            [.optionOnScreenOnly, .excludeDesktopElements],
            kCGNullWindowID
        ) as? [[String: Any]] else { return }

        let selfPid = Int(ProcessInfo.processInfo.processIdentifier)
        var fullscreenRects: [CGRect] = []
        for entry in infoList {
            guard let layer = entry[kCGWindowLayer as String] as? Int, layer == 0 else { continue }
            guard let pid = entry[kCGWindowOwnerPID as String] as? Int, pid != selfPid else { continue }
            if let alpha = entry[kCGWindowAlpha as String] as? Double, alpha < 0.95 { continue }
            if let owner = entry[kCGWindowOwnerName as String] as? String {
                if owner == "Dock" || owner == "Window Server" || owner == "Finder" { continue }
            }
            guard let bDict = entry[kCGWindowBounds as String] as? [String: Any],
                  let rect = CGRect(dictionaryRepresentation: bDict as CFDictionary) else { continue }
            fullscreenRects.append(rect)
        }

        var changed = false
        for wall in walls {
            let b = wall.cgBounds
            let covered = fullscreenRects.contains { r in
                abs(r.origin.x - b.origin.x) <= 4.0 &&
                abs(r.origin.y - b.origin.y) <= 4.0 &&
                r.width >= b.width - 4.0 &&
                r.height >= b.height - 4.0
            }
            if wall.isOccluded != covered {
                wall.isOccluded = covered
                changed = true
            }
        }
        if changed {
            syncPauseState()
        }
    }

    // MARK: - Menu Bar Controller

    private func setupStatusBar() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let button = item.button {
            if #available(macOS 11.0, *),
               let img = NSImage(systemSymbolName: "sparkles", accessibilityDescription: "Ghost Matrix Wallpaper") {
                img.isTemplate = true
                button.image = img
            } else {
                button.title = "日"
            }
            button.toolTip = "Ghost Matrix 3D Wallpaper"
        }
        statusItem = item
        rebuildMenu()
    }

    private func rebuildMenu() {
        let menu = NSMenu()

        let header = NSMenuItem(title: "Ghost Matrix 3D v2.0", action: nil, keyEquivalent: "")
        header.isEnabled = false
        statusHeaderItem = header
        menu.addItem(header)
        menu.addItem(.separator())

        let pauseItem = NSMenuItem(
            title: userPaused ? "Resume Wallpaper" : "Pause Wallpaper",
            action: #selector(togglePause),
            keyEquivalent: "p"
        )
        pauseItem.target = self
        pauseMenuItem = pauseItem
        menu.addItem(pauseItem)

        let rebootItem = NSMenuItem(
            title: "Trigger Hard Reboot Now",
            action: #selector(triggerRebootNow),
            keyEquivalent: "r"
        )
        rebootItem.target = self
        menu.addItem(rebootItem)
        menu.addItem(.separator())

        // Theme submenu
        let themeMenu = NSMenu()
        for (idx, name) in themeNames.enumerated() {
            let mi = NSMenuItem(title: name, action: #selector(selectTheme(_:)), keyEquivalent: "")
            mi.tag = idx
            mi.target = self
            mi.state = (themePreset == idx) ? .on : .off
            themeMenu.addItem(mi)
        }
        let themeRoot = NSMenuItem(title: "Color Theme", action: nil, keyEquivalent: "")
        themeRoot.submenu = themeMenu
        menu.addItem(themeRoot)

        // FPS submenu
        let fpsMenu = NSMenu()
        for fps in fpsChoices {
            let label = fps == 30 ? "30 FPS (Lowest Load)" : (fps == 45 ? "45 FPS (Balanced)" : "60 FPS (Smooth)")
            let mi = NSMenuItem(title: label, action: #selector(selectFps(_:)), keyEquivalent: "")
            mi.tag = fps
            mi.target = self
            mi.state = (targetFps == fps) ? .on : .off
            fpsMenu.addItem(mi)
        }
        let fpsRoot = NSMenuItem(title: "Frame Rate Cap", action: nil, keyEquivalent: "")
        fpsRoot.submenu = fpsMenu
        menu.addItem(fpsRoot)

        // Quality submenu
        let qualMenu = NSMenu()
        for (idx, name) in qualityNames.enumerated() {
            let mi = NSMenuItem(title: name, action: #selector(selectQuality(_:)), keyEquivalent: "")
            mi.tag = idx
            mi.target = self
            mi.state = (quality == idx) ? .on : .off
            qualMenu.addItem(mi)
        }
        let qualRoot = NSMenuItem(title: "Visual Quality", action: nil, keyEquivalent: "")
        qualRoot.submenu = qualMenu
        menu.addItem(qualRoot)

        // Scene Effects submenu
        let fxMenu = NSMenu()
        let cityItem = NSMenuItem(title: "3D Glyph Megacity", action: #selector(toggleCity), keyEquivalent: "")
        cityItem.target = self
        cityItem.state = showCity ? .on : .off
        fxMenu.addItem(cityItem)

        let cloudItem = NSMenuItem(title: "Volumetric Gradient Clouds", action: #selector(toggleClouds), keyEquivalent: "")
        cloudItem.target = self
        cloudItem.state = showClouds ? .on : .off
        fxMenu.addItem(cloudItem)

        let rbItem = NSMenuItem(title: "Hard Reboot (Every 5–10 min)", action: #selector(toggleReboot), keyEquivalent: "")
        rbItem.target = self
        rbItem.state = enableReboot ? .on : .off
        fxMenu.addItem(rbItem)

        fxMenu.addItem(.separator())

        let fsItem = NSMenuItem(title: "Auto-Pause on Fullscreen", action: #selector(toggleAutoPauseFullscreen), keyEquivalent: "")
        fsItem.target = self
        fsItem.state = autoPauseFullscreen ? .on : .off
        fxMenu.addItem(fsItem)

        let fxRoot = NSMenuItem(title: "Scene & Power", action: nil, keyEquivalent: "")
        fxRoot.submenu = fxMenu
        menu.addItem(fxRoot)

        menu.addItem(.separator())

        let quitItem = NSMenuItem(title: "Quit Ghost Matrix Wallpaper", action: #selector(quitApp), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)

        statusItem?.menu = menu
        refreshStatusText()
    }

    private func refreshStatusText() {
        let stateText: String
        if userPaused {
            stateText = "Paused"
        } else if systemSuspended {
            stateText = "Sleeping"
        } else if !walls.isEmpty && walls.allSatisfy({ autoPauseFullscreen && $0.isOccluded }) {
            stateText = "Auto-Paused (Fullscreen)"
        } else if lowPowerActive {
            stateText = "Low Power • \(effectiveFps) FPS • Eco"
        } else {
            let qLabel = effectiveQuality == 0 ? "Eco" : (effectiveQuality == 1 ? "Balanced" : "Full")
            stateText = "Active • \(effectiveFps) FPS • \(qLabel)"
        }
        statusHeaderItem?.title = "Ghost Matrix 3D — \(stateText)"
        pauseMenuItem?.title = userPaused ? "Resume Wallpaper" : "Pause Wallpaper"
    }

    @objc private func togglePause() {
        userPaused.toggle()
        syncPauseState()
    }

    @objc private func triggerRebootNow() {
        if userPaused {
            userPaused = false
            syncPauseState()
        }
        for wall in walls where wall.isLoaded {
            wall.webView.evaluateJavaScript(
                "window.ghostMatrixAPI && window.ghostMatrixAPI.triggerReboot();",
                completionHandler: nil
            )
        }
    }

    @objc private func selectTheme(_ sender: NSMenuItem) {
        themePreset = sender.tag
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func selectFps(_ sender: NSMenuItem) {
        targetFps = sender.tag
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func selectQuality(_ sender: NSMenuItem) {
        quality = sender.tag
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func toggleCity() {
        showCity.toggle()
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func toggleClouds() {
        showClouds.toggle()
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func toggleReboot() {
        enableReboot.toggle()
        savePreferences()
        rebuildMenu()
        syncAllWalls()
    }

    @objc private func toggleAutoPauseFullscreen() {
        autoPauseFullscreen.toggle()
        if !autoPauseFullscreen {
            for wall in walls { wall.isOccluded = false }
        }
        savePreferences()
        rebuildMenu()
        syncPauseState()
    }

    @objc private func quitApp() {
        NSApp.terminate(nil)
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let delegate = DesktopWallpaperDelegate()
app.delegate = delegate
app.run()
