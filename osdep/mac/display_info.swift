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

class DisplayInfo {
    let log: LogHelper

    let lock: NSLock = NSLock()
    var csp = pl_color_space()

    init(screen: NSScreen, log: LogHelper) {
        self.log = log
        update(screen: screen)
    }

    func update(screen: NSScreen) {
        let newCsp = cspFrom(screen: screen)

        lock.withLock { csp = newCsp }
    }

    func preferredCsp() -> pl_color_space {
        return lock.withLock { csp }
    }

    private func cspFrom(screen: NSScreen) -> pl_color_space {
        var cspNew = pl_color_space()

        // only p3 and sRGB are available to check in AppKit
        cspNew.primaries = screen.canRepresent(.p3) ? PL_COLOR_PRIM_DISPLAY_P3 : PL_COLOR_PRIM_BT_709
        if let prim = pl_raw_primaries_get(cspNew.primaries) {
            cspNew.hdr.prim = prim.pointee
        }

        // Apple Displays and reference profiles only
        let reference = Float(screen.maximumReferenceExtendedDynamicRangeColorComponentValue)
        let current = Float(screen.maximumExtendedDynamicRangeColorComponentValue)
        let potential = Float(screen.maximumPotentialExtendedDynamicRangeColorComponentValue)

        log.verbose("Display Primaries: \(cspNew.primaries == PL_COLOR_PRIM_DISPLAY_P3 ? "P3" : "sRGB") - " +
                    "EDR Scale (reference: \(reference), current: \(current), potential: \(potential))")

        // SDR Display
        if potential <= 1.0 && reference <= 1.0 {
            cspNew.transfer = PL_COLOR_TRC_SRGB
            return cspNew
        }

        // the max EDR values are relative float values
        // 1.0 equals reference white 203 nits (PL_COLOR_SDR_WHITE)
        // 1e-6 equals min black level (PL_COLOR_HDR_BLACK)
        // scale max luma by max EDR values relative to assumed reference white
        let edrScale = max(reference > 1.0 ? reference : current, 1.0)
        cspNew.transfer = PL_COLOR_TRC_PQ
        cspNew.hdr.max_luma = PL_COLOR_SDR_WHITE * edrScale
        cspNew.hdr.max_cll = cspNew.hdr.max_luma
        cspNew.hdr.min_luma = PL_COLOR_HDR_BLACK

        log.verbose("Display Max Luma: \(cspNew.hdr.max_luma)")

        return cspNew
    }
}
