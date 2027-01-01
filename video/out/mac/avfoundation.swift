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
import AVFoundation

class AVFoundationCommon: Common {
    var layer: CALayer!
    var display: AVSampleBufferDisplayLayer!
    var video: CALayer!
    var osd: CALayer!
    var nextOSD: [CALayer]?
    var osdID: Int64 = -1
    var osdRes = mp_osd_res()
    var scale: CGFloat = 1
    let vsync = NSCondition()
    var vsyncCount: UInt64 = 0

    var renderer: AVQueuedSampleBufferRendering {
#if HAVE_MACOS_14_FEATURES
        if #available(macOS 14.0, *) { return display.sampleBufferRenderer }
#endif
        return display
    }

    var rendererFailed: Bool {
#if HAVE_MACOS_14_FEATURES
        if #available(macOS 14.0, *) {
            return display.sampleBufferRenderer.status == .failed
        }
#endif
        return display.status == .failed
    }

    @objc init(_ vo: UnsafeMutablePointer<vo>) {
        let log = LogHelper(mp_log_new(vo, vo.pointee.log, "mac"))
        let option = OptionHelper(vo, vo.pointee.global)
        super.init(option, log)
        eventsLock.withLock { self.vo = vo }
        input = InputHelper(vo.pointee.input_ctx, option)

        DispatchQueue.main.sync {
            layer = CALayer()
            layer.backgroundColor = NSColor.black.cgColor
            layer.masksToBounds = true
            video = CALayer()
            video.masksToBounds = true
            display = AVSampleBufferDisplayLayer()
            display.videoGravity = .resize
#if HAVE_MACOS_26_FEATURES
            if #available(macOS 26.0, *) { display.preferredDynamicRange = .high }
#endif
            video.addSublayer(display)
            layer.addSublayer(video)
            osd = CALayer()
            layer.addSublayer(osd)
            initMisc(vo)
        }
    }

    @objc func config(_ vo: UnsafeMutablePointer<vo>) -> Bool {
        eventsLock.withLock { self.vo = vo }
        DispatchQueue.main.sync {
            let previousActiveApp = getActiveApp()
            initApp()
            let (screen, wr, forcePosition) = getInitProperties(vo)
            if window == nil {
                initView(vo, layer)
                initWindow(vo, previousActiveApp)
                initWindowState()
            }
            if forcePosition {
                window?.updateFrame(wr, screen)
            } else if option.vo.auto_window_resize {
                window?.updateSize(wr.size)
            }
            if option.vo.focus_on == 2 { NSApp.activate(ignoringOtherApps: true) }
            windowDidResize()
        }
        resize(vo)
        return true
    }

    @objc func resize(_ vo: UnsafeMutablePointer<vo>) {
        DispatchQueue.main.sync {
            let size = window?.framePixel.size ?? .zero
            vo.pointee.dwidth = Int32(size.width)
            vo.pointee.dheight = Int32(size.height)
            scale = window?.backingScaleFactor ?? 1
            osd.frame = layer.bounds
        }
        var src = mp_rect()
        var dst = mp_rect()
        vo_get_src_dst_rects(vo, &src, &dst, &osdRes)
        if let params = vo.pointee.params {
            DispatchQueue.main.sync {
                let sx = CGFloat(dst.x1 - dst.x0) / (CGFloat(src.x1 - src.x0) * scale)
                let sy = CGFloat(dst.y1 - dst.y0) / (CGFloat(src.y1 - src.y0) * scale)
                let w = CGFloat(params.pointee.w), h = CGFloat(params.pointee.h)
                let rotated = params.pointee.rotate % 180 != 0
                let rw = rotated ? h : w, rh = rotated ? w : h
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                video.frame = CGRect(x: CGFloat(dst.x0) / scale, y: CGFloat(dst.y0) / scale,
                    width: CGFloat(dst.x1 - dst.x0) / scale, height: CGFloat(dst.y1 - dst.y0) / scale)
                display.bounds = CGRect(x: 0, y: 0, width: w, height: h)
                display.position = CGPoint(x: (rw / 2 - CGFloat(src.x0)) * sx,
                                           y: (rh / 2 - CGFloat(src.y0)) * sy)
                display.transform = CATransform3DConcat(
                    CATransform3DMakeRotation(CGFloat(params.pointee.rotate) * .pi / 180, 0, 0, 1),
                    CATransform3DMakeScale(sx, sy, 1))
                CATransaction.commit()
            }
        }
        osdID = -1
        vo.pointee.want_redraw = true
    }

    // Read the actual window display; never switch policy on transient EDR
    // headroom changes caused by brightness, other windows or playback state.
    @objc func prefersPQForDolby5() -> Bool {
        var eligible = false
        DispatchQueue.main.sync {
            guard let screen = window?.screen,
                  let number = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber
            else { return }
            eligible = CGDisplayIsBuiltin(number.uint32Value) != 0 &&
                screen.maximumReferenceExtendedDynamicRangeColorComponentValue == 0 &&
                abs(screen.maximumPotentialExtendedDynamicRangeColorComponentValue - 2) < 0.01
        }
        return eligible
    }

    @objc func drawOSD(_ vo: UnsafeMutablePointer<vo>, pts: Double) {
        var formats = [Bool](repeating: false, count: Int(SUBBITMAP_COUNT.rawValue))
        formats[Int(SUBBITMAP_BGRA.rawValue)] = true
        guard let list = osd_render(vo.pointee.osd, osdRes, pts, 0, &formats) else { return }
        defer { ta_free(list) }
        guard list.pointee.change_id != osdID else { return }
        osdID = list.pointee.change_id
        var layers: [CALayer] = []
        let colorspace = CGColorSpace(name: CGColorSpace.sRGB)!
        for i in 0..<Int(list.pointee.num_items) {
            guard let sub = list.pointee.items[i] else { continue }
            for j in 0..<Int(sub.pointee.num_parts) {
                let part = sub.pointee.parts[j]
                guard part.w > 0, part.h > 0, let bitmap = part.bitmap else { continue }
                let count = Int(part.stride * (part.h - 1) + part.w * 4)
                let data = Data(bytes: bitmap, count: count) as CFData
                guard let provider = CGDataProvider(data: data),
                      let image = CGImage(width: Int(part.w), height: Int(part.h),
                        bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: Int(part.stride),
                        space: colorspace,
                        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue)
                            .union(.byteOrder32Little),
                        provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
                else { continue }
                let overlay = CALayer()
                overlay.contents = image
                overlay.frame = CGRect(x: CGFloat(part.x) / scale, y: CGFloat(part.y) / scale,
                    width: CGFloat(part.dw) / scale, height: CGFloat(part.dh) / scale)
                overlay.contentsScale = scale
                layers.append(overlay)
            }
        }
        nextOSD = layers
    }

    @objc func present(_ pointer: UnsafeRawPointer?, displaySynced: Bool) {
        let sample = pointer.map { Unmanaged<CMSampleBuffer>.fromOpaque($0).takeUnretainedValue() }
        if displaySynced {
            vsync.lock()
            let count = vsyncCount
            let deadline = Date(timeIntervalSinceNow: 0.1)
            while vsyncCount == count {
                if !vsync.wait(until: deadline) { break }
            }
            vsync.unlock()
        }
        DispatchQueue.main.sync {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if let overlays = nextOSD { osd.sublayers = overlays }
            video.isHidden = sample == nil
            if rendererFailed {
                log.warning("Video renderer failed; flushing before the next frame")
                renderer.flush()
            }
            if let sample = sample { renderer.enqueue(sample) }
            CATransaction.commit()
        }
        nextOSD = nil
    }

    @objc func reset() {
        DispatchQueue.main.sync { renderer.flush() }
        osdID = -1
    }

    @objc func uninit(_ vo: UnsafeMutablePointer<vo>) {
        window?.waitForAnimation()
        DispatchQueue.main.sync {
            renderer.flush()
            window?.delegate = nil
            window?.close()
            uninitCommon()
        }
    }

    override func windowDidResize() { flagEvents(VO_EVENT_RESIZE | VO_EVENT_EXPOSE) }

    // A paused frame also needs a new policy decision after a display move.
    override func windowDidChangeScreen() { flagEvents(VO_EVENT_EXPOSE) }
    override func windowDidChangeScreenProfile() { flagEvents(VO_EVENT_EXPOSE) }

    override func displayLinkCallback(_ displayLink: CVDisplayLink,
                                      _ inNow: UnsafePointer<CVTimeStamp>,
                                      _ inOutputTime: UnsafePointer<CVTimeStamp>,
                                      _ flagsIn: CVOptionFlags,
                                      _ flagsOut: UnsafeMutablePointer<CVOptionFlags>) -> CVReturn {
        vsync.lock()
        vsyncCount &+= 1
        vsync.signal()
        vsync.unlock()
        return kCVReturnSuccess
    }

    override func windowDidChangeBackingProperties() {
        layer.contentsScale = window?.backingScaleFactor ?? 1
        windowDidResize()
    }

    override func windowDidChangeOcclusionState() { flagEvents(VO_EVENT_EXPOSE) }
}
