import AppKit
import Darwin
import UniformTypeIdentifiers

private let setupID = "com.fabzter.spaceanimalsrecomp.setup"
private let systemPath = "/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin"

struct LocalInstall {
    let root: URL
    let payload: String

    static func status(_ path: URL, kind: mode_t) -> stat? {
        var info = stat()
        guard lstat(path.path, &info) == 0, info.st_mode & S_IFMT == kind else { return nil }
        return info
    }

    static func ordinary(_ path: URL, kind: mode_t) -> Bool {
        guard status(path, kind: kind) != nil else { return false }
        var next = path.deletingLastPathComponent()
        while next.path != "/" {
            guard status(next, kind: S_IFDIR) != nil else { return false }
            next.deleteLastPathComponent()
        }
        return true
    }

    func player() -> URL? {
        let fm = FileManager.default
        let marker = root.appendingPathComponent(".setup-owner")
        let expectedMarker = Data("\(setupID)/v1\n".utf8)
        guard payload.range(of: "^[0-9a-f]{64}$", options: .regularExpression) != nil,
              Self.ordinary(root, kind: S_IFDIR),
              let info = Self.status(root, kind: S_IFDIR), info.st_uid == geteuid(), info.st_mode & 0o077 == 0,
              let info = Self.status(marker, kind: S_IFREG), info.st_size == expectedMarker.count,
              (try? Data(contentsOf: marker)) == expectedMarker,
              let dirs = try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: []) else { return nil }
        struct Receipt: Decodable { let payload: String }
        var newest: (URL, Date)?
        for run in dirs where run.lastPathComponent.hasPrefix("build-") {
            guard UUID(uuidString: String(run.lastPathComponent.dropFirst(6))) != nil,
                  Self.status(run, kind: S_IFDIR) != nil else { continue }
            let ready = run.appendingPathComponent("ready.json")
            guard let info = Self.status(ready, kind: S_IFREG), info.st_size > 0, info.st_size < 1024,
                  let data = try? Data(contentsOf: ready),
                  let receipt = try? JSONDecoder().decode(Receipt.self, from: data), receipt.payload == payload,
                  let date = try? ready.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate,
                  newest.map({ date >= $0.1 }) ?? true else { continue }
            let app = run.appendingPathComponent("SpaceAnimalsRecomp.app", isDirectory: true)
            let exec = app.appendingPathComponent("Contents/MacOS/launch")
            let player = app.appendingPathComponent("Contents/MacOS/recomp_main")
            let manifest = run.appendingPathComponent("recomp/build/full/manifest.txt")
            let plist = app.appendingPathComponent("Contents/Info.plist")
            guard [exec, player, plist, manifest].allSatisfy({ Self.ordinary($0, kind: S_IFREG) }),
                  fm.isExecutableFile(atPath: exec.path), fm.isExecutableFile(atPath: player.path),
                  Self.ordinary(run.appendingPathComponent("save", isDirectory: true), kind: S_IFDIR) else { continue }
            newest = (app, date)
        }
        return newest?.0
    }
}

final class SetupWindow: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private let resources = Bundle.main.resourceURL!
    private var workspace: LocalInstall {
        let root = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support", isDirectory: true)
            .appendingPathComponent(setupID, isDirectory: true)
        let id = (try? String(contentsOf: resources.appendingPathComponent("setup-id.txt"), encoding: .utf8)) ?? ""
        return LocalInstall(root: root, payload: id.trimmingCharacters(in: .whitespacesAndNewlines))
    }
    private var window: NSWindow!
    private let status = NSTextField(wrappingLabelWithString: "")
    private let selection = NSTextField(labelWithString: "No .nup selected")
    private let interpreter = NSTextField(labelWithString: "No Python selected")
    private let shaderCompiler = NSTextField(labelWithString: "glslang: Homebrew (automatic)")
    private let log = NSTextView()
    private let spinner = NSProgressIndicator()
    private var chooseNup: NSButton!
    private var choosePython: NSButton!
    private var chooseGlslang: NSButton!
    private var resetGlslang: NSButton!
    private var check: NSButton!
    private var build: NSButton!
    private var cancel: NSButton!
    private var play: NSButton!
    private var process: Process?
    private var cancellationRequested = false
    private var nup: URL?
    private var glslang: URL?
    private var python: URL? = ["/opt/homebrew/bin/python3.13", "/opt/homebrew/bin/python3"].compactMap { path in
        FileManager.default.isExecutableFile(atPath: path) ? URL(fileURLWithPath: path) : nil
    }.first

    func applicationDidFinishLaunching(_ notification: Notification) {
        let menu = NSMenu()
        let applicationItem = NSMenuItem()
        menu.addItem(applicationItem)
        applicationItem.submenu = NSMenu()
        applicationItem.submenu?.addItem(withTitle: "Quit SpaceAnimalsRecomp Setup",
                                         action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        let editItem = NSMenuItem(title: "Edit", action: nil, keyEquivalent: "")
        menu.addItem(editItem)
        editItem.submenu = NSMenu(title: "Edit")
        editItem.submenu?.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editItem.submenu?.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        NSApp.mainMenu = menu

        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 780, height: 625),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
        window.title = "SpaceAnimalsRecomp Setup"
        window.minSize = NSSize(width: 670, height: 515)
        window.delegate = self
        window.isReleasedWhenClosed = false
        let content = NSView()
        window.contentView = content
        let title = NSTextField(labelWithString: "Build Star Fox on your Mac")
        title.font = .systemFont(ofSize: 24, weight: .semibold)
        let intro = NSTextField(wrappingLabelWithString: "Choose your legally obtained Nintendo Switch 2 .nup with " +
            "Star Fox update 2.0.0 (v131072). Setup builds locally, keeps each attempt and its saves separate, " +
            "and does not upload or copy your dump. Keep the .nup at its original path to play. Allow at least 6 GB of free space for the build.")
        intro.maximumNumberOfLines = 0
        selection.lineBreakMode = .byTruncatingMiddle
        interpreter.lineBreakMode = .byTruncatingMiddle
        shaderCompiler.lineBreakMode = .byTruncatingMiddle
        for label in [selection, interpreter, shaderCompiler] {
            label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        }
        chooseNup = button("Choose .nup…", #selector(selectNup))
        choosePython = button("Choose Python…", #selector(selectPython))
        chooseGlslang = button("Choose glslang…", #selector(selectGlslang))
        resetGlslang = button("Use Homebrew", #selector(useHomebrewGlslang))
        let instructions = button("Prerequisite Instructions…", #selector(showInstructions))
        check = button("Check Prerequisites", #selector(checkPrerequisites))
        build = button("Build Game", #selector(startBuild))
        cancel = button("Cancel", #selector(cancelBuild))
        play = button("Open Built Game", #selector(openGame))
        spinner.style = .spinning
        spinner.controlSize = .small
        spinner.isDisplayedWhenStopped = false
        spinner.setContentHuggingPriority(.required, for: .horizontal)

        let scroll = NSScrollView()
        scroll.hasVerticalScroller = true
        scroll.borderType = .bezelBorder
        log.isEditable = false
        log.isSelectable = true
        log.isRichText = false
        log.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
        log.textContainerInset = NSSize(width: 8, height: 8)
        log.isVerticallyResizable = true
        log.autoresizingMask = [.width]
        log.textContainer?.widthTracksTextView = true
        log.setAccessibilityLabel("Local setup log")
        log.frame = scroll.contentView.bounds
        scroll.documentView = log
        scroll.heightAnchor.constraint(greaterThanOrEqualToConstant: 120).isActive = true

        let layout = NSStackView(views: [title, intro, row(choosePython, interpreter),
                                        row(chooseGlslang, resetGlslang, shaderCompiler), row(chooseNup, selection),
                                        row(instructions, check), row(build, play, cancel, spinner), status, scroll])
        layout.orientation = .vertical
        layout.alignment = .leading
        layout.spacing = 10
        content.addSubview(layout)
        layout.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            layout.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 22),
            layout.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -22),
            layout.topAnchor.constraint(equalTo: content.topAnchor, constant: 22),
            layout.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -22),
            intro.widthAnchor.constraint(equalTo: layout.widthAnchor),
            status.widthAnchor.constraint(equalTo: layout.widthAnchor),
            scroll.widthAnchor.constraint(equalTo: layout.widthAnchor),
        ])
        updateButtons()
        status.stringValue = play.isEnabled ? "A completed build is ready to open." : "Check prerequisites and choose your .nup to begin."
        window.center()
        window.makeKeyAndOrderFront(nil)
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        updateButtons()
        window.makeKeyAndOrderFront(nil)
        return true
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        if process == nil { return true }
        append("\nCancel the current task and wait for it to stop before closing Setup.\n")
        return false
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let window else { return .terminateNow }
        return windowShouldClose(window) ? .terminateNow : .terminateCancel
    }

    private func button(_ text: String, _ action: Selector) -> NSButton {
        NSButton(title: text, target: self, action: action)
    }

    private func row(_ views: NSView...) -> NSStackView {
        let stack = NSStackView(views: views)
        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 8
        return stack
    }

    @objc private func selectNup() {
        let panel = NSOpenPanel()
        panel.message = "Choose your Star Fox .nup file (update 2.0.0)."
        panel.allowedContentTypes = [UTType(filenameExtension: "nup") ?? .data]
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.resolvesAliases = false
        panel.beginSheetModal(for: window) { [weak self] response in
            guard response == .OK, let self, let path = panel.url else { return }
            nup = path
            selection.stringValue = path.lastPathComponent
            selection.toolTip = path.path
            updateButtons()
        }
    }

    @objc private func selectPython() {
        let panel = NSOpenPanel()
        panel.message = "Choose the executable at bin/python in your arm64 Python 3.13+ virtual environment."
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.resolvesAliases = false
        if let python { panel.directoryURL = python.deletingLastPathComponent() }
        panel.beginSheetModal(for: window) { [weak self] response in
            guard response == .OK, let self, let path = panel.url else { return }
            if FileManager.default.isExecutableFile(atPath: path.path) {
                python = path
            } else {
                status.stringValue = "Select an executable Python interpreter, not a folder or source file."
            }
            updateButtons()
        }
    }

    @objc private func selectGlslang() {
        let panel = NSOpenPanel()
        panel.message = "Choose a trusted arm64 glslang or glslangValidator executable already installed on this Mac."
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.resolvesAliases = false
        if let glslang { panel.directoryURL = glslang.deletingLastPathComponent() }
        panel.beginSheetModal(for: window) { [weak self] response in
            guard response == .OK, let self, let path = panel.url else { return }
            glslang = path
            status.stringValue = "Selected glslang. Click Check Prerequisites to validate it."
            updateButtons()
        }
    }

    @objc private func useHomebrewGlslang() {
        glslang = nil
        status.stringValue = "Using Homebrew glslang. Click Check Prerequisites to validate it."
        updateButtons()
    }

    @objc private func showInstructions() {
        let alert = NSAlert()
        alert.messageText = "Install prerequisites yourself"
        alert.informativeText = "Install Apple's Command Line Tools or Xcode, and native arm64 Homebrew. " +
          "Setup never installs packages. Example commands for Terminal:"
        let instructions = NSTextView(frame: NSRect(x: 0, y: 0, width: 560, height: 135))
        instructions.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        instructions.isEditable = false
        instructions.string = """
            xcode-select --install
            brew install python@3.13 glslang sdl3 molten-vk
            /opt/homebrew/bin/python3.13 -m venv "$HOME/.spaceanimals-setup-venv"
            "$HOME/.spaceanimals-setup-venv/bin/python" -m pip install \\
              capstone==5.0.7 lz4==4.4.5 zstandard==0.25.0

            Use Choose Python… to select that environment's bin/python.
            Already have glslang? Select it with Choose glslang… instead.
            """
        alert.accessoryView = instructions
        alert.addButton(withTitle: "OK")
        alert.beginSheetModal(for: window)
    }

    @objc private func checkPrerequisites() { start(mode: "check", input: nil) }

    @objc private func startBuild() {
        guard let nup else { return }
        start(mode: "build", input: nup)
    }

    @objc private func cancelBuild() {
        guard let process, process.isRunning else { return }
        cancellationRequested = true
        status.stringValue = "Cancelling…"
        cancel.isEnabled = false
        process.terminate()
    }

    @objc private func openGame() {
        guard process == nil, let app = workspace.player() else {
            status.stringValue = "No complete matching build was found. Check prerequisites and build the game."
            updateButtons()
            return
        }
        let configuration = NSWorkspace.OpenConfiguration()
        configuration.allowsRunningApplicationSubstitution = false
        NSWorkspace.shared.openApplication(at: app, configuration: configuration) { [weak self] _, error in
            DispatchQueue.main.async {
                if let error { self?.status.stringValue = "Could not open the local game: \(error.localizedDescription)" }
            }
        }
    }

    private func updateButtons() {
        let idle = process == nil
        chooseNup.isEnabled = idle
        choosePython.isEnabled = idle
        chooseGlslang.isEnabled = idle
        resetGlslang.isEnabled = idle && glslang != nil
        check.isEnabled = idle && python != nil
        build.isEnabled = idle && nup != nil && python != nil
        play.isEnabled = idle && workspace.player() != nil
        cancel.isEnabled = !idle && !cancellationRequested
        if idle { spinner.stopAnimation(nil) } else { spinner.startAnimation(nil) }
        interpreter.stringValue = python?.path ?? "Choose arm64 Python 3.13+ (see instructions)."
        interpreter.toolTip = python?.path
        shaderCompiler.stringValue = glslang?.path ?? "glslang: Homebrew (automatic)"
        shaderCompiler.toolTip = glslang?.path
    }

    private func append(_ message: String) {
        guard let storage = log.textStorage else { return }
        storage.append(NSAttributedString(string: message,
            attributes: [.font: NSFont.monospacedSystemFont(ofSize: 12, weight: .regular), .foregroundColor: NSColor.textColor]))
        if storage.length > 160_000 {
            storage.deleteCharacters(in: NSRange(location: 0, length: storage.length - 130_000))
        }
        log.scrollRangeToVisible(NSRange(location: storage.length, length: 0))
    }

    private func start(mode: String, input: URL?) {
        guard process == nil, let python else { return }
        let previousPlayer = input == nil ? nil : workspace.player()
        let proc = Process()
        let pipe = Pipe()
        proc.executableURL = python
        proc.currentDirectoryURL = resources
        proc.environment = ["PATH": systemPath, "LC_ALL": "en_US.UTF-8", "PYTHONNOUSERSITE": "1",
                            "HOME": FileManager.default.homeDirectoryForCurrentUser.path]
        proc.arguments = ["-I", "-B", "-u", resources.appendingPathComponent("setup_worker.py").path, mode,
                          "--parent", String(getpid())]
        if let glslang { proc.arguments?.append(contentsOf: ["--glslang", glslang.path]) }
        if let input {
            proc.arguments?.append(contentsOf: ["--nup", input.path, "--root", workspace.root.path])
        }
        proc.standardInput = FileHandle.nullDevice
        proc.standardOutput = pipe
        proc.standardError = pipe
        log.string = ""
        do {
            try proc.run()
        } catch {
            status.stringValue = "Couldn't start Python. Choose the executable inside your virtual environment."
            append("\(error.localizedDescription)\n")
            return
        }
        process = proc
        cancellationRequested = false
        status.stringValue = (input == nil ? "Checking prerequisites…" : "Building locally. This can take a while…")
        updateButtons()
        try? pipe.fileHandleForWriting.close()
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            var pending = Data()
            while let bytes = try? pipe.fileHandleForReading.read(upToCount: 8192), !bytes.isEmpty {
                pending.append(bytes)
                if let last = pending.lastIndex(of: 10) {
                    let end = pending.index(after: last)
                    let text = String(decoding: pending[..<end], as: UTF8.self)
                    pending.removeSubrange(..<end)
                    DispatchQueue.main.async { [weak self] in self?.append(text) }
                } else if pending.count > 32768 {
                    let text = String(decoding: pending, as: UTF8.self)
                    pending.removeAll()
                    DispatchQueue.main.async { [weak self] in self?.append(text) }
                }
            }
            let tail = String(decoding: pending, as: UTF8.self)
            proc.waitUntilExit()
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                append(tail)
                process = nil
                updateButtons()
                if cancellationRequested || proc.terminationStatus == 130 {
                    status.stringValue = "Cancelled. Incomplete attempts cannot be opened."
                } else if proc.terminationReason != .exit || proc.terminationStatus != 0 {
                    status.stringValue = "\(input == nil ? "Prerequisite check" : "Build") failed (status \(proc.terminationStatus)). See the log."
                } else if input == nil {
                    status.stringValue = "Prerequisites are ready. Choose your .nup and build."
                } else if let current = workspace.player(), current != previousPlayer {
                    status.stringValue = "Build complete. Open Built Game to play."
                } else {
                    status.stringValue = "Setup returned but no complete matching game was found. See the log."
                }
            }
        }
    }
}

let app = NSApplication.shared
let delegate = SetupWindow()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
