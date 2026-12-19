/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

import Cocoa

class View: NSView, CALayerDelegate {
    unowned var common: Common
    var input: InputHelper? { return common.input }

    var tracker: NSTrackingArea?
    var hasMouseDown: Bool = false
    var lastMouseDownEvent: NSEvent?
    var hostWindowObservers: [NSObjectProtocol] = []

    override var isFlipped: Bool { return true }
    override var acceptsFirstResponder: Bool {
        return !common.isEmbedded || (input?.keyboardEnabled() ?? true)
    }

    override var isOpaque: Bool {
        if let metalLayer = layer as? CAMetalLayer {
            return metalLayer.isOpaque
        }

        return true
    }

    init(frame: NSRect, common com: Common) {
        common = com
        super.init(frame: frame)
        autoresizingMask = [.width, .height]
        wantsBestResolutionOpenGLSurface = true
        wantsExtendedDynamicRangeOpenGLSurface = true
        // embedded, drops belong to the host
        if !common.isEmbedded {
            registerForDraggedTypes([ .fileURL, .URL, .string ])
        }
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    deinit {
        hostWindowObservers.forEach { NotificationCenter.default.removeObserver($0) }
    }

    // embedded (--wid): mouse input follows --input-cursor, keyboard input
    // --input-vo-keyboard, and what mpv doesn't take goes on to the host
    override func hitTest(_ point: NSPoint) -> NSView? {
        if common.isEmbedded && !(input?.mouseEnabled() ?? true) { return nil }
        return super.hitTest(point)
    }

    // the host's application doesn't route keys to mpv, so they arrive here as
    // first responder, after AppKit offered them to the host's menus
    override func keyDown(with event: NSEvent) {
        if !common.isEmbedded || !processKey(event) { super.keyDown(with: event) }
    }

    override func keyUp(with event: NSEvent) {
        if !common.isEmbedded || !processKey(event) { super.keyUp(with: event) }
    }

    func processKey(_ event: NSEvent) -> Bool {
        guard let input = input, input.keyboardEnabled() else { return false }
        return input.processKey(event: event, menuKeyEquivalents: false)
    }

    // embedded there is no window delegate, so follow the view and its window
    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        if common.isEmbedded { common.windowDidResize() }
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        if !common.isEmbedded { return }
        common.windowDidChangeBackingProperties()
        common.flagEvents(VO_EVENT_DPI)
    }

    override func viewDidHide() {
        super.viewDidHide()
        if !common.isEmbedded { return }
        common.updateEmbeddedState()
        common.setCursorVisibility(true)
    }

    override func viewDidUnhide() {
        super.viewDidUnhide()
        if !common.isEmbedded { return }
        if common.updateEmbeddedState().visible {
            common.windowDidChangeOcclusionState()
            common.updateCursorVisibility()
        }
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        hostWindowObservers.forEach { NotificationCenter.default.removeObserver($0) }
        hostWindowObservers.removeAll()
        if !common.isEmbedded { return }
        common.updateEmbeddedState()
        // detached from the host's window, mpv doesn't draw
        guard let host = window else {
            common.setCursorVisibility(true)
            return
        }

        observe(NSWindow.didChangeScreenNotification, of: host) { view in
            view.common.updateEmbeddedState()
            view.common.updateDisplaylink()
            view.common.windowDidChangeScreen()
        }
        observe(NSWindow.didChangeScreenProfileNotification, of: host) { view in
            view.common.updateEmbeddedState()
            view.common.windowDidChangeScreenProfile()
        }
        observe(NSWindow.didChangeOcclusionStateNotification, of: host) { view in
            if view.common.updateEmbeddedState().visible {
                view.common.windowDidChangeOcclusionState()
                view.common.updateCursorVisibility()
            }
        }
        observe(NSWindow.didBecomeKeyNotification, of: host) { view in
            view.common.updateCursorVisibility()
        }
        observe(NSWindow.didResignKeyNotification, of: host) { view in
            // the view stays first responder, so a held key never sees its key up
            view.input?.put(key: MP_INPUT_RELEASE_ALL)
            view.common.setCursorVisibility(true)
        }

        common.updateDisplaylink()
        common.windowDidChangeBackingProperties()
        common.flagEvents(VO_EVENT_DPI)
        common.updateICCProfile()
    }

    func observe(_ name: Notification.Name, of host: NSWindow, _ action: @escaping (View) -> Void) {
        let observer = NotificationCenter.default.addObserver(forName: name, object: host,
                                                              queue: .main) { [weak self] _ in
            if let view = self { action(view) }
        }
        hostWindowObservers.append(observer)
    }

    override func updateTrackingAreas() {
        if let tracker = self.tracker {
            removeTrackingArea(tracker)
        }

        tracker = NSTrackingArea(rect: bounds,
            options: [.activeAlways, .mouseEnteredAndExited, .mouseMoved, .enabledDuringMouseDrag],
            owner: self, userInfo: nil)
        // here tracker is guaranteed to be none-nil
        addTrackingArea(tracker!)

        if containsMouseLocation() && (!common.isEmbedded || input?.mouseEnabled() ?? true) {
            input?.put(key: SWIFT_KEY_MOUSE_LEAVE)
        }
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        guard let types = sender.draggingPasteboard.types else { return [] }
        if types.contains(.fileURL) || types.contains(.URL) || types.contains(.string) {
            return .copy
        }
        return []
    }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        let pb = sender.draggingPasteboard
        guard let types = pb.types else { return false }
        var files: [String] = []

        if types.contains(.fileURL) || types.contains(.URL) {
             guard let urls = pb.readObjects(forClasses: [NSURL.self]) as? [URL] else { return false }
             files = urls.map { $0.absoluteString }
        } else if types.contains(.string) {
            guard let str = pb.string(forType: .string) else { return false }
            files = str.components(separatedBy: "\n").compactMap {
                let url = $0.trimmingCharacters(in: .whitespacesAndNewlines)
                let path = (url as NSString).expandingTildeInPath
                if url.isUrl() { return url }
                if path.starts(with: "/") { return path }
                return nil
            }
        }
        if files.isEmpty { return false }
        input?.handleDnd(files: files)
        return true
    }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool {
        return true
    }

    override func becomeFirstResponder() -> Bool {
        return true
    }

    override func resignFirstResponder() -> Bool {
        // embedded, the host can take the focus while a key is held down
        if common.isEmbedded {
            input?.put(key: MP_INPUT_RELEASE_ALL)
        }
        return true
    }

    override func mouseEntered(with event: NSEvent) {
        if input?.mouseEnabled() ?? true {
            input?.put(key: SWIFT_KEY_MOUSE_ENTER)
        }
        common.updateCursorVisibility()
    }

    override func mouseExited(with event: NSEvent) {
        if input?.mouseEnabled() ?? true {
            input?.put(key: SWIFT_KEY_MOUSE_LEAVE)
        }
        common.titleBar?.hide()
        common.setCursorVisibility(true)
    }

    override func mouseMoved(with event: NSEvent) {
        signalMouseMovement(event)
        common.titleBar?.show()
    }

    override func mouseDragged(with event: NSEvent) {
        signalMouseMovement(event)
    }

    override func mouseDown(with event: NSEvent) {
        hasMouseDown = event.clickCount <= 1
        input?.processMouse(event: event)
        lastMouseDownEvent = event
    }

    override func mouseUp(with event: NSEvent) {
        hasMouseDown = false
        common.window?.isMoving = false
        input?.processMouse(event: event)
    }

    override func rightMouseDown(with event: NSEvent) {
        hasMouseDown = event.clickCount <= 1
        input?.processMouse(event: event)
    }

    override func rightMouseUp(with event: NSEvent) {
        hasMouseDown = false
        input?.processMouse(event: event)
    }

    override func otherMouseDown(with event: NSEvent) {
        hasMouseDown = event.clickCount <= 1
        input?.processMouse(event: event)
    }

    override func otherMouseUp(with event: NSEvent) {
        hasMouseDown = false
        input?.processMouse(event: event)
    }

    override func magnify(with event: NSEvent) {
        // pinching scales mpv's own window; the host's window is the host's
        if common.isEmbedded {
            super.magnify(with: event)
            return
        }
        common.window?.isAnimating = event.phase != .ended
        event.phase == .ended ? common.windowDidEndLiveResize() : common.windowWillStartLiveResize()
        common.window?.addWindowScale(Double(event.magnification))
    }

    func signalMouseMovement(_ event: NSEvent) {
        var point = convert(event.locationInWindow, from: nil)
        point = convertToBacking(point)
        point.y = -point.y

        if !(common.window?.isMoving ?? false) {
            input?.setMouse(position: point)
        }
    }

    override func scrollWheel(with event: NSEvent) {
        input?.processWheel(event: event)
    }

    func containsMouseLocation() -> Bool {
        if common.isEmbedded {
            guard let host = window else { return false }
            return visibleRect.contains(convert(host.mouseLocationOutsideOfEventStream, from: nil))
        }

        var topMargin: CGFloat = 0.0
        let menuBarHeight = NSApp.mainMenu?.menuBarHeight ?? 23.0

        guard let window = common.window else { return false }
        guard var vF = window.screen?.frame else { return false }

        if window.isInFullscreen && (menuBarHeight > 0) {
            topMargin = TitleBar.height + 1 + menuBarHeight
        }

        vF.size.height -= topMargin

        let vFW = window.convertFromScreen(vF)
        let vFV = convert(vFW, from: nil)
        let pt = convert(window.mouseLocationOutsideOfEventStream, from: nil)

        var clippedBounds = bounds.intersection(vFV)
        if !window.isInFullscreen {
            clippedBounds.origin.y += TitleBar.height
            clippedBounds.size.height -= TitleBar.height
        }
        return clippedBounds.contains(pt)
    }

    func canHideCursor() -> Bool {
        if common.isEmbedded && !(input?.mouseEnabled() ?? true) { return false }
        guard let window = common.isEmbedded ? self.window : common.window else { return false }
        return !hasMouseDown && containsMouseLocation() && window.isKeyWindow
    }
}
