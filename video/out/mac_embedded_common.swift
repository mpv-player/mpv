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

class EmbeddedCommon: MacCommon {
    struct HostState {
        var size: CGSize = .zero
        var screen: NSScreen?
        var isVisible: Bool = false
        var hasSize: Bool { return size.width >= 1 && size.height >= 1 }
    }

    let hostLock = NSLock()
    var hostState = HostState()

    override var framePixelSize: CGSize { return hostLock.withLock { hostState.size } }

    override func config(_ vo: UnsafeMutablePointer<vo>) -> Bool {
        DispatchQueue.main.sync {
            if view == nil, let layer = self.layer, let pointer = UnsafeRawPointer(bitPattern: Int(option.vo.WinID)) {
                let host: NSView = TypeHelper.bridge(ptr: pointer)
                let view = EmbeddedView(frame: host.bounds, common: self)
                view.unregisterDraggedTypes()
                initView(view, layer)
                host.addSubview(view)
            }

            windowDidResize()
            updateICCProfile()
        }

        return true
    }

    override func isVisible() -> Bool {
        let state = hostLock.withLock { hostState }
        return state.hasSize && (state.isVisible || option.vo.force_render)
    }

    override func getCurrentScreen() -> NSScreen? {
        return hostLock.withLock { hostState.screen } ?? NSScreen.main
    }

    override func setCursorVisibility(_ visible: Bool) {
        if input?.mouseEnabled() ?? true { super.setCursorVisibility(visible) }
    }

    func updateHostState() {
        guard let view = self.view else { return }
        let state = HostState(
            size: view.convertToBacking(view.bounds).size,
            screen: view.window?.screen,
            isVisible: view.window?.occlusionState.contains(.visible) ?? false && !view.isHiddenOrHasHiddenAncestor
        )
        hostLock.withLock { hostState = state }
    }

    override func windowDidResize() {
        updateHostState()
        if hostLock.withLock({ hostState.hasSize }) { super.windowDidResize() }
    }

    override func windowDidChangeScreen() {
        updateHostState()
        updateDisplaylink()
        updateICCProfile()
    }

    override func windowDidChangeOcclusionState() {
        updateHostState()
        updateCursorVisibility()
        super.windowDidChangeOcclusionState()
    }
}
