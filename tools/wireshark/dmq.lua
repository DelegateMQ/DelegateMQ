-- dmq.lua
-- @see https://github.com/DelegateMQ/DelegateMQ
-- Wireshark dissector for the DelegateMQ remote delegate wire format.
--
-- Every DelegateMQ message on UDP or TCP starts with a 10-byte header, all
-- fields big-endian (see src/delegate-mq/port/transport/common/DmqHeader.h):
--
--   offset 0  uint16  marker     0xAA55
--   offset 2  uint8   node ID    sender's node ID; 0 = unset
--   offset 3  uint8   version    wire protocol version (1)
--   offset 4  uint16  remote ID  DelegateRemoteId; 0 = ACK
--   offset 6  uint16  sequence   per-sender sequence number
--   offset 8  uint16  length     payload length in bytes (0 for an ACK)
--   offset 10 payload            serializer output (not decoded here)
--
-- An ACK is a bare header with remote ID 0 that echoes the sequence number of
-- the message it acknowledges.
--
-- UDP carries one message per datagram. TCP is a byte stream of back-to-back
-- messages; where it doesn't continue with a marker (a capture started
-- mid-stream), the bytes up to the next header are skipped. The serial transport adds a CRC and is not handled here.
--
-- Topic names: DelegateMQ has no discovery protocol, so remote IDs can't be
-- mapped to topic names from the traffic alone. Load a table that sets
-- entries in the global `dmq_topics`, e.g. dmq_topics[100] = "cell/cmd/run".
-- A remote ID is a channel that may carry several topics, so an entry is a
-- free-form label shown as the Topic field. See README.md.

local dmq = Proto("dmq", "DelegateMQ")
-- TCP needs stream reassembly, so it gets its own entry point. Messages still
-- show as "DelegateMQ" with the same dmq.* fields.
local dmq_tcp = Proto("dmq_tcp", "DelegateMQ over TCP")

local MARKER = 0xAA55
local VERSION = 1
local HEADER_SIZE = 10
local ACK_REMOTE_ID = 0
local FIRST_RESERVED_ID = 0xFF00    -- 0xFF00-0xFFFF belong to the library

-- Filled by topic table files (see README.md). Declared here as well so
-- load order between this file and the table files doesn't matter.
dmq_topics = dmq_topics or {}

-- Remote IDs DelegateMQ reserves (docs/WIRE-PROTOCOL.md section 2.3): the
-- diagnostic consoles' packets (SpyPacket.h, NodePackets.h), which
-- SpyReporter/SpyBridge and NodeReporter/NodeBridge send as one DelegateMQ
-- message each, and LinkNode's heartbeat. A topic table file may override them.
local RESERVED_IDS = {
    [0xFFFE] = "[dmq-spy] SpyPacket",
    [0xFFFD] = "[dmq-monitor] NodeInfoPacket",
    [0xFFFC] = "[dmq-monitor] NodeHealthPacket",
    [0xFFFB] = "[dmq-thread] ThreadStatsPacket",
    [0xFFFA] = "[LinkNode] heartbeat",
}
for id, label in pairs(RESERVED_IDS) do
    if dmq_topics[id] == nil then
        dmq_topics[id] = label
    end
end

local f = dmq.fields
f.marker  = ProtoField.uint16("dmq.marker", "Marker", base.HEX)
f.node    = ProtoField.uint8("dmq.node", "Node ID", base.DEC)
f.version = ProtoField.uint8("dmq.version", "Version", base.DEC)
f.id      = ProtoField.uint16("dmq.id", "Remote ID", base.DEC_HEX)
f.seq     = ProtoField.uint16("dmq.seq", "Sequence", base.DEC)
f.length  = ProtoField.uint16("dmq.length", "Payload Length", base.DEC)
f.topic   = ProtoField.string("dmq.topic", "Topic")
f.ack     = ProtoField.bool("dmq.ack", "ACK")
f.payload = ProtoField.bytes("dmq.payload", "Payload")

local ef_bad_marker = ProtoExpert.new("dmq.bad_marker", "Invalid DelegateMQ marker",
    expert.group.MALFORMED, expert.severity.ERROR)
local ef_bad_version = ProtoExpert.new("dmq.bad_version", "Unsupported DelegateMQ protocol version",
    expert.group.PROTOCOL, expert.severity.ERROR)
local ef_truncated = ProtoExpert.new("dmq.truncated", "Payload shorter than header length",
    expert.group.MALFORMED, expert.severity.ERROR)
local ef_trailing = ProtoExpert.new("dmq.trailing", "Extra bytes after payload",
    expert.group.MALFORMED, expert.severity.WARN)
local ef_ack_payload = ProtoExpert.new("dmq.ack_payload", "ACK with non-zero payload length",
    expert.group.PROTOCOL, expert.severity.WARN)
local ef_short = ProtoExpert.new("dmq.short", "Datagram shorter than a DelegateMQ header",
    expert.group.MALFORMED, expert.severity.ERROR)
dmq.experts = { ef_bad_marker, ef_bad_version, ef_truncated, ef_trailing, ef_ack_payload, ef_short }

dmq.prefs.udp_ports = Pref.range("UDP ports", "", "UDP ports to decode as DelegateMQ, e.g. 5010-5013", 65535)
dmq.prefs.tcp_ports = Pref.range("TCP ports", "", "TCP ports to decode as DelegateMQ", 65535)
dmq.prefs.heuristic = Pref.bool("Detect on any UDP port",
    true, "Recognize DelegateMQ on any UDP port by its 0xAA55 marker")

-- Add one message's summary to the Info column. The dissector can be called
-- more than once for a frame (a TCP segment that ends one message and holds
-- others), so each summary is fenced: clear() then removes only what other
-- protocols wrote.
local function add_info(pinfo, text)
    pinfo.cols.protocol = "DMQ"
    pinfo.cols.info:clear()
    pinfo.cols.info:append((tostring(pinfo.cols.info) ~= "" and " | " or "") .. text)
    pinfo.cols.info:fence()
end

-- Dissect the message whose header starts at offset; the caller has checked
-- that all of the header was captured. is_stream: on TCP, other messages
-- follow this one, and a payload that runs past the segment isn't an error.
--
-- A capture with a snapshot length keeps only the start of a packet, so sizes
-- are checked against the reported length (on the wire), and only reads are
-- limited to the captured length.
local function dissect_message(tvb, offset, pinfo, tree, is_stream)
    local marker  = tvb(offset, 2):uint()
    local node    = tvb(offset + 2, 1):uint()
    local version = tvb(offset + 3, 1):uint()
    local id      = tvb(offset + 4, 2):uint()
    local seq     = tvb(offset + 6, 2):uint()
    local length  = tvb(offset + 8, 2):uint()
    local is_ack = (id == ACK_REMOTE_ID)
    local topic  = dmq_topics[id]

    local available = tvb:reported_length_remaining(offset) - HEADER_SIZE
    local payload_len = math.min(length, tvb:len() - offset - HEADER_SIZE)

    local subtree = tree:add(dmq, tvb(offset, HEADER_SIZE + payload_len))

    local marker_item = subtree:add(f.marker, tvb(offset, 2))
    if marker ~= MARKER then
        marker_item:add_proto_expert_info(ef_bad_marker)
    end

    subtree:add(f.node, tvb(offset + 2, 1))
    local version_item = subtree:add(f.version, tvb(offset + 3, 1))
    if version ~= VERSION then
        version_item:add_proto_expert_info(ef_bad_version)
    end

    subtree:add(f.id, tvb(offset + 4, 2))
    subtree:add(f.ack, is_ack):set_generated()
    if topic then
        subtree:add(f.topic, topic):set_generated()
    end
    subtree:add(f.seq, tvb(offset + 6, 2))

    local length_item = subtree:add(f.length, tvb(offset + 8, 2))
    if is_ack and length ~= 0 then
        length_item:add_proto_expert_info(ef_ack_payload)
    end
    if not is_stream then
        if length > available then
            length_item:add_proto_expert_info(ef_truncated)
        elseif length < available then
            length_item:add_proto_expert_info(ef_trailing,
                string.format("%d extra bytes after payload", available - length))
        end
    end

    if payload_len > 0 then
        local payload_item = subtree:add(f.payload, tvb(offset + HEADER_SIZE, payload_len))
        if payload_len < length then
            payload_item:append_text(string.format(" [%d of %d bytes]", payload_len, length))
        end
    end

    local info
    if is_ack then
        info = string.format("ACK node=%d seq=%d", node, seq)
    else
        info = string.format(id >= FIRST_RESERVED_ID and "node=%d ID=0x%04X%s seq=%d len=%d"
            or "node=%d ID=%d%s seq=%d len=%d", node, id,
            topic and (" (" .. topic .. ")") or "", seq, length)
    end
    subtree:append_text(", " .. info)
    add_info(pinfo, info)
end

-- UDP: one message per datagram.
local function dissect_udp(tvb, pinfo, tree)
    if tvb:reported_length_remaining() < HEADER_SIZE then
        local subtree = tree:add(dmq, tvb())
        subtree:add_proto_expert_info(ef_short)
        add_info(pinfo, string.format("short datagram, %d bytes", tvb:reported_length_remaining()))
        return tvb:len()
    end
    if tvb:len() < HEADER_SIZE then
        return 0    -- the capture cut the header short: nothing to say about it
    end
    dissect_message(tvb, 0, pinfo, tree, false)
    return tvb:len()
end

function dmq.dissector(tvb, pinfo, tree)
    return dissect_udp(tvb, pinfo, tree)
end

-- TCP: find where the next message starts at or after offset; tvb:len() if it
-- doesn't. A marker at offset itself is where the stream says a message
-- starts. Further on, the two marker bytes could be payload, so the version
-- must match too. The first bytes of a header at the end of the segment count:
-- the next segment decides.
local MARKER_BYTES = string.char(math.floor(MARKER / 256), MARKER % 256)
local HEADER_PATTERN = MARKER_BYTES .. "." .. string.char(VERSION)
local function find_message(tvb, offset)
    local bytes = tvb:raw(offset, tvb:len() - offset)
    local head = bytes:sub(1, #MARKER_BYTES)
    if head == MARKER_BYTES:sub(1, #head) then
        return offset
    end
    local first = bytes:find(HEADER_PATTERN)
    if first then
        return offset + first - 1
    end
    for tail = math.min(3, #bytes), 1, -1 do
        local last = bytes:sub(-tail, -tail + 1)
        if last == MARKER_BYTES:sub(1, math.min(tail, 2)) then
            return tvb:len() - tail
        end
    end
    return tvb:len()
end

-- TCP: walk the messages in the segment. One that continues in the next
-- segment is handed back to Wireshark to reassemble. Without reassembly
-- (turned off, or the capture cut the segment short) its start is shown.
--
-- Not dissect_tcp_pdus(): it takes the length field on trust, so a capture
-- started mid-stream would read one from payload bytes, wait for up to 64 KB
-- and swallow the messages in them.
function dmq_tcp.dissector(tvb, pinfo, tree)
    local captured = tvb:len()
    local can_reassemble = pinfo.can_desegment > 0
        and captured == tvb:reported_length_remaining()
    local offset = 0

    local function reassemble(more)
        pinfo.desegment_offset = offset
        pinfo.desegment_len = more
        return captured
    end

    while offset < captured do
        local start = find_message(tvb, offset)
        if start > offset then
            local skipped = start - offset
            local text = string.format("%d bytes skipped: no DelegateMQ marker", skipped)
            local subtree = tree:add(dmq, tvb(offset, skipped))
            subtree:append_text(", " .. text)
            subtree:add_proto_expert_info(ef_bad_marker, text)
            add_info(pinfo, text)
            offset = start
        end

        local left = captured - offset
        if left == 0 then
            break
        end
        if left < HEADER_SIZE then
            if can_reassemble then
                return reassemble(DESEGMENT_ONE_MORE_SEGMENT)
            end
            local text = string.format("%d bytes of a header", left)
            tree:add(dmq, tvb(offset, left)):append_text(", " .. text)
            add_info(pinfo, text)
            break
        end
        local size = HEADER_SIZE + tvb(offset + 8, 2):uint()
        if size > left and can_reassemble then
            return reassemble(size - left)
        end
        dissect_message(tvb, offset, pinfo, tree, true)
        offset = offset + math.min(size, left)
    end
    return captured
end

-- Heuristic: claim a UDP datagram if it starts with the marker and its length
-- field is consistent with the datagram size. The version isn't checked: a peer
-- built from another DelegateMQ version is claimed and flagged, since that
-- mismatch is a likely reason to be looking at the capture.
local function heuristic_udp(tvb, pinfo, tree)
    if not dmq.prefs.heuristic then
        return false
    end
    if tvb:len() < HEADER_SIZE or tvb(0, 2):uint() ~= MARKER then
        return false
    end
    local id     = tvb(4, 2):uint()
    local length = tvb(8, 2):uint()
    if HEADER_SIZE + length ~= tvb:reported_length_remaining() then
        return false
    end
    if id == ACK_REMOTE_ID and length ~= 0 then
        return false
    end
    dissect_udp(tvb, pinfo, tree)
    pinfo.conversation = dmq
    return true
end

dmq:register_heuristic("udp", heuristic_udp)

-- Explicit port registration from preferences (Decode As also works).
local registered_udp, registered_tcp = "", ""
function dmq.prefs_changed()
    local udp_table = DissectorTable.get("udp.port")
    local tcp_table = DissectorTable.get("tcp.port")
    if registered_udp ~= "" then udp_table:remove(registered_udp, dmq) end
    if registered_tcp ~= "" then tcp_table:remove(registered_tcp, dmq_tcp) end
    registered_udp = dmq.prefs.udp_ports
    registered_tcp = dmq.prefs.tcp_ports
    if registered_udp ~= "" then udp_table:add(registered_udp, dmq) end
    if registered_tcp ~= "" then tcp_table:add(registered_tcp, dmq_tcp) end
end

DissectorTable.get("udp.port"):add_for_decode_as(dmq)
DissectorTable.get("tcp.port"):add_for_decode_as(dmq_tcp)
