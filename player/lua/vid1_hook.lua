--[[
This file is part of mpv.

mpv is free software; you can redistribute it and/or
modify it under the terms of the GNU Lesser General Public
License as published by the Free Software Foundation; either
version 2.1 of the License, or (at your option) any later version.

mpv is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Lesser General Public License for more details.

You should have received a copy of the GNU Lesser General Public License
along with mpv.  If not, see <http://www.gnu.org/licenses/>.
]]

local mp = require "mp"
local msg = require "mp.msg"
local utils = require "mp.utils"

local MAX_MANIFEST_SIZE = 2 * 1024 * 1024
local MAX_IMAGE_SIZE = 10 * 1000 * 1000
local HEADER_SIZE = 16
local MAGIC = "VID1"

local bit
pcall(function() bit = require "bit" end)
bit = bit or _G.bit32

local function xor_fallback(a, b)
    local result, place = 0, 1
    for _ = 1, 8 do
        local aa, bb = a % 2, b % 2
        if aa ~= bb then
            result = result + place
        end
        a, b, place = math.floor(a / 2), math.floor(b / 2), place * 2
    end
    return result
end

local function xor_byte(a, b)
    if bit then
        return bit.band(bit.bxor(a, b), 0xFF)
    end
    return xor_fallback(a, b)
end

local function xor_u32(a, b)
    if bit then
        local value = bit.bxor(a, b)
        return value < 0 and value + 0x100000000 or value
    end
    local result, place = 0, 1
    for _ = 1, 4 do
        result = result + xor_byte(a % 256, b % 256) * place
        a, b, place = math.floor(a / 256), math.floor(b / 256), place * 256
    end
    return result
end

local crc_table = {}
for i = 0, 255 do
    local value = i
    for _ = 1, 8 do
        if value % 2 == 1 then
            value = xor_u32(math.floor(value / 2), 0xEDB88320)
        else
            value = math.floor(value / 2)
        end
    end
    crc_table[i] = value
end

local function crc32(data)
    local crc = 0xFFFFFFFF
    for i = 1, #data do
        local index = xor_byte(crc % 256, data:byte(i))
        crc = xor_u32(math.floor(crc / 256), crc_table[index])
    end
    return xor_u32(crc, 0xFFFFFFFF)
end

local function trim(value)
    return value:match("^%s*(.-)%s*$")
end

local function is_http_url(url)
    return url:match("^https?://") ~= nil
end

local function manifest_candidate(url)
    local path = url:match("^[^?#]*") or url
    return path:lower():match("%.m3u8$") ~= nil
end

local function local_path(url)
    if url:match("^file://") then
        url = url:gsub("^file://", "")
        url = url:gsub("%%(%x%x)", function(hex)
            return string.char(tonumber(hex, 16))
        end)
    end
    return url
end

local function read_local_file(path, limit)
    local file, err = io.open(path, "rb")
    if not file then
        return nil, err
    end
    local data = file:read(limit + 1)
    file:close()
    if not data then
        return nil, "empty or unreadable file"
    end
    if #data > limit then
        return nil, "file exceeds size limit"
    end
    return data
end

local function fetch(url, limit, timeout, callback)
    if not is_http_url(url) then
        local data, err = read_local_file(local_path(url), limit)
        callback(data, err)
        return
    end

    local args = {
        "curl", "--fail", "--location", "--silent", "--show-error",
        "--proto", "=http,https", "--proto-redir", "=http,https",
        "--connect-timeout", "5", "--max-time", tostring(timeout),
        "--max-filesize", tostring(limit), "--output", "-", url,
    }
    mp.command_native_async({
        _name = "subprocess",
        args = args,
        capture_stdout = true,
        capture_stderr = true,
        capture_size = limit,
        playback_only = true,
    }, function(success, result, err)
        if not success or not result or result.status ~= 0 then
            local detail = result and result.stderr or err or "curl failed"
            callback(nil, trim(detail))
            return
        end
        callback(result.stdout or "")
    end)
end

local function resolve_url(base, path)
    if path:match("^https?://") then
        return path
    end
    if path:match("^[%a][%w+%.%-]*:") then
        return path
    end
    if path:match("^//") then
        local scheme = base:match("^(https?):")
        return (scheme or "https") .. ":" .. path
    end
    if is_http_url(base) then
        base = base:match("^[^?#]*")
        local scheme, authority, base_path =
            base:match("^(https?)://([^/]+)(/[^?#]*)")
        if not authority then
            scheme, authority, base_path = base:match("^(https?)://([^/]+)")
            base_path = "/"
        end
        if path:sub(1, 1) == "/" then
            return scheme .. "://" .. authority .. path
        end
        local directory = (base_path or "/"):match("^(.*)/") or ""
        return scheme .. "://" .. authority .. directory .. "/" .. path
    end
    local directory = utils.split_path(local_path(base))
    return utils.join_path(directory, local_path(path))
end

local function parse_fields(value)
    local fields = {}
    for item in value:gmatch("[^,]+") do
        local equal = item:find("=", 1, true)
        if equal then
            fields[trim(item:sub(1, equal - 1))] = trim(item:sub(equal + 1))
        end
    end
    return fields
end

local function parse_playlist(text, base_url)
    local groups = {}
    local pending = {}
    local duration
    local target_duration = 1

    for raw_line in text:gmatch("[^\r\n]+") do
        local line = trim(raw_line)
        if line:match("^#EXT%-X%-TARGETDURATION:") then
            local value = tonumber(line:match(":(.+)$"))
            if not value or value < 1 or value > 86400 or value % 1 ~= 0 then
                return nil, "invalid target duration"
            end
            target_duration = value
        elseif line:match("^#EXTINF:") then
            duration = tonumber(line:match("^#EXTINF:([%d%.]+)"))
            if not duration or duration <= 0 or duration > 86400 then
                return nil, "invalid EXTINF duration"
            end
        elseif line:match("^#EXT%-X%-VID1%-PART:") then
            local fields = parse_fields(line:sub(18))
            local crc_text = fields.CRC32
            local part = {
                segment = tonumber(fields.SEG),
                chunk = tonumber(fields.CHUNK),
                offset = tonumber(fields.OFFSET),
                bytes = tonumber(fields.BYTES),
                crc = crc_text and tonumber(crc_text, 16),
                url = fields.S3_URL or fields.URL,
            }
            if not part.segment or not part.chunk or not part.offset or
               not part.bytes or not part.crc or not part.url or
               part.segment % 1 ~= 0 or part.chunk % 1 ~= 0 or
               part.offset % 1 ~= 0 or part.bytes % 1 ~= 0 or
               not crc_text:match("^%x%x%x%x%x%x%x%x$") or
               part.crc > 0xFFFFFFFF or
               part.segment < 0 or part.chunk < 0 or part.offset < 0 or
               part.bytes < 0 or part.bytes > MAX_IMAGE_SIZE - HEADER_SIZE then
                return nil, "invalid VID1 part metadata"
            end
            pending[#pending + 1] = part
        elseif line ~= "" and line:sub(1, 1) ~= "#" and #pending > 0 then
            if not duration or #pending == 0 then
                return nil, "VID1 segment is missing EXTINF or parts"
            end
            local segment_id = pending[1].segment
            table.sort(pending, function(a, b) return a.chunk < b.chunk end)
            for _, part in ipairs(pending) do
                if part.segment ~= segment_id then
                    return nil, "mixed segment IDs in VID1 segment"
                end
                part.url = resolve_url(base_url, part.url)
                if is_http_url(base_url) and not is_http_url(part.url) then
                    return nil, "unsupported URL scheme in remote VID1 playlist"
                end
                if not is_http_url(part.url) and
                   part.url:match("^[%a][%w+%.%-]*:") then
                    return nil, "unsupported VID1 part URL scheme"
                end
            end
            groups[#groups + 1] = {
                id = segment_id,
                duration = duration,
                parts = pending,
            }
            pending = {}
            duration = nil
        end
    end

    if #pending > 0 then
        return nil, "VID1 segment has no following URI line"
    end
    if #groups == 0 then
        return nil, "VID1 playlist contains no segments"
    end
    table.sort(groups, function(a, b) return a.id < b.id end)

    local expected_chunk = 0
    local max_duration = 0
    for _, group in ipairs(groups) do
        max_duration = math.max(max_duration, group.duration)
        for _, part in ipairs(group.parts) do
            if part.chunk ~= expected_chunk then
                return nil, "VID1 playlist has missing or duplicate chunks"
            end
            expected_chunk = expected_chunk + 1
        end
    end
    return groups, math.max(math.ceil(target_duration), math.ceil(max_duration))
end

local function read_u32(data, pos)
    local a, b, c, d = data:byte(pos, pos + 3)
    if not d then
        return nil
    end
    return ((a * 256 + b) * 256 + c) * 256 + d
end

local function extract_part(data, part)
    local header = part.offset + 1
    if header + HEADER_SIZE - 1 > #data or
       data:sub(header, header + 3) ~= MAGIC then
        return nil, "VID1 header is missing or invalid at chunk " .. part.chunk
    end
    local chunk = read_u32(data, header + 4)
    local size = read_u32(data, header + 8)
    local expected_crc = read_u32(data, header + 12)
    if chunk ~= part.chunk or size ~= part.bytes or
       header + HEADER_SIZE + size - 1 > #data then
        return nil, "VID1 chunk metadata mismatch at chunk " .. part.chunk
    end
    local payload = data:sub(header + HEADER_SIZE, header + HEADER_SIZE + size - 1)
    if crc32(payload) ~= expected_crc or expected_crc ~= part.crc then
        return nil, "VID1 CRC32 check failed at chunk " .. part.chunk
    end
    return payload
end

local resources = {}

local function remove_files(files)
    for _, path in ipairs(files) do
        os.remove(path)
    end
end

local function cleanup_current()
    local path = mp.get_property("stream-open-filename", "")
    if resources[path] then
        remove_files(resources[path])
        resources[path] = nil
    end
end

local function continue_with_error(hook, files, error)
    msg.error("VID1: " .. error)
    if files then
        remove_files(files)
    end
    hook:cont()
end

local function convert_vid1(text, source, hook)
    local groups, target_duration_or_error = parse_playlist(text, source)
    if not groups then
        continue_with_error(hook, nil, target_duration_or_error)
        return
    end
    local target_duration = target_duration_or_error

    local base = os.tmpname()
    os.remove(base)
    local playlist_path = base .. ".m3u8"
    local directory, playlist_name = utils.split_path(playlist_path)
    local files = {playlist_path}
    local index = 1

    local function finish(error)
        if error then
            continue_with_error(hook, files, error)
            return
        end
        local lines = {
            "#EXTM3U",
            "#EXT-X-VERSION:3",
            "#EXT-X-TARGETDURATION:" .. target_duration,
            "#EXT-X-MEDIA-SEQUENCE:0",
            "#EXT-X-PLAYLIST-TYPE:VOD",
        }
        for i, group in ipairs(groups) do
            local filename = playlist_name .. string.format(".segment%04d.ts", i - 1)
            lines[#lines + 1] = string.format("#EXTINF:%.3f,", group.duration)
            lines[#lines + 1] = filename
        end
        lines[#lines + 1] = "#EXT-X-ENDLIST"

        local file, err = io.open(playlist_path, "wb")
        if not file then
            continue_with_error(hook, files, err or "cannot write temporary playlist")
            return
        end
        local ok, write_error = file:write(table.concat(lines, "\n"), "\n")
        local close_ok, close_error = file:close()
        if not ok or not close_ok then
            continue_with_error(hook, files, write_error or close_error or
                                "cannot write temporary playlist")
            return
        end

        resources[playlist_path] = files
        msg.info("VID1 image segments reconstructed; starting playback")
        local ok, err = mp.set_property("stream-open-filename", playlist_path)
        if not ok then
            resources[playlist_path] = nil
            continue_with_error(hook, files, err or "cannot switch to rebuilt playlist")
            return
        end
        hook:cont()
    end

    local function process_segment()
        if index > #groups then
            finish()
            return
        end
        local group = groups[index]
        local filename = playlist_name .. string.format(".segment%04d.ts", index - 1)
        local path = utils.join_path(directory, filename)
        files[#files + 1] = path
        local output, err = io.open(path, "wb")
        if not output then
            finish(err or "cannot create temporary segment")
            return
        end

        local part_index = 1
        local function process_part()
            if part_index > #group.parts then
                local ok, close_error = output:close()
                if not ok then
                    finish(close_error or "cannot close temporary segment")
                    return
                end
                index = index + 1
                process_segment()
                return
            end

            local part = group.parts[part_index]
            fetch(part.url, MAX_IMAGE_SIZE, 60, function(image, fetch_error)
                if not image then
                    output:close()
                    finish("cannot fetch chunk " .. part.chunk .. ": " ..
                           (fetch_error or "unknown error"))
                    return
                end
                local payload, decode_error = extract_part(image, part)
                if not payload then
                    output:close()
                    finish(decode_error)
                    return
                end
                local ok, write_error = output:write(payload)
                if not ok then
                    output:close()
                    finish(write_error or "cannot write temporary segment")
                    return
                end
                part_index = part_index + 1
                process_part()
            end)
        end
        process_part()
    end

    process_segment()
end

local function handle_manifest(text, source, hook)
    if not text:find("#EXT%-X%-VID1%-MODE:EOF") then
        hook:cont()
        return
    end
    convert_vid1(text, source, hook)
end

mp.add_hook("on_load", 5, function(hook)
    local source = mp.get_property("stream-open-filename", "")
    if not manifest_candidate(source) then
        return
    end

    if is_http_url(source) then
        hook:defer()
        fetch(source, MAX_MANIFEST_SIZE, 8, function(text, err)
            if not text then
                msg.verbose("VID1 probe skipped: " .. (err or "cannot read playlist"))
                hook:cont()
                return
            end
            handle_manifest(text, source, hook)
        end)
    else
        local text, err = read_local_file(local_path(source), MAX_MANIFEST_SIZE)
        if not text then
            msg.verbose("VID1 probe skipped: " .. (err or "cannot read playlist"))
            return
        end
        if text:find("#EXT%-X%-VID1%-MODE:EOF") then
            hook:defer()
            convert_vid1(text, source, hook)
        end
    end
end)

mp.register_event("end-file", cleanup_current)
mp.register_event("shutdown", function()
    for _, files in pairs(resources) do
        remove_files(files)
    end
    resources = {}
end)
