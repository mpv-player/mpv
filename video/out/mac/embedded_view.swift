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

class EmbeddedView: View {
    var windowObservers: [NSObjectProtocol] = []

    override var acceptsFirstResponder: Bool { return input?.keyboardEnabled() ?? true }

    override func resignFirstResponder() -> Bool {
        input?.put(key: MP_INPUT_RELEASE_ALL)
        return true
    }

    override func keyDown(with event: NSEvent) {
        if !processKey(event) { super.keyDown(with: event) }
    }

    override func keyUp(with event: NSEvent) {
        if !processKey(event) { super.keyUp(with: event) }
    }

    func processKey(_ event: NSEvent) -> Bool {
        if acceptsFirstResponder { return input?.processKey(event: event) ?? false }
        input?.put(key: MP_INPUT_RELEASE_ALL)
        return false
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        return input?.mouseEnabled() ?? true ? super.hitTest(point) : nil
    }

    override func containsMouseLocation() -> Bool {
        guard let window = window else { return false }
        return window.contentView?.hitTest(window.mouseLocationOutsideOfEventStream) === self
    }

    override func magnify(with event: NSEvent) {
        nextResponder?.magnify(with: event)
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        common.windowDidResize()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        common.windowDidChangeBackingProperties()
        common.flagEvents(VO_EVENT_DPI)
    }

    override func viewDidHide() {
        super.viewDidHide()
        common.windowDidChangeOcclusionState()
    }

    override func viewDidUnhide() {
        super.viewDidUnhide()
        common.windowDidChangeOcclusionState()
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        input?.put(key: MP_INPUT_RELEASE_ALL)
        windowObservers.forEach { NotificationCenter.default.removeObserver($0) }
        windowObservers.removeAll()

        if window != nil {
            observe(NSWindow.didChangeScreenNotification) { $0.windowDidChangeScreen() }
            observe(NSWindow.didChangeScreenProfileNotification) { $0.windowDidChangeScreen() }
            observe(NSWindow.didChangeOcclusionStateNotification) { $0.windowDidChangeOcclusionState() }
            observe(NSWindow.didBecomeKeyNotification) { $0.updateCursorVisibility() }
            observe(NSWindow.didResignKeyNotification) {
                $0.input?.put(key: MP_INPUT_RELEASE_ALL)
                $0.setCursorVisibility(true)
            }
            common.windowDidChangeScreen()
        }

        common.windowDidChangeOcclusionState()
    }

    func observe(_ name: Notification.Name, _ action: @escaping (Common) -> Void) {
        windowObservers.append(NotificationCenter.default.addObserver(
            forName: name,
            object: window,
            queue: .main,
            using: { [weak self] (_) in if let common = self?.common { action(common) } }
        ))
    }
}
