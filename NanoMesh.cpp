#include "NanoMesh.h"
#include <string.h>

#ifdef ARDUINO
#include <Arduino.h>
#else
#include <chrono>
#endif

#define MULTIPART_RECEIVE_TIMEOUT 2000

#define AGE_INCREMENT_INTERVAL 10000

static void remove_expired_known_devices(NanoMesh &rf) {
    uint8_t write = 0;
    for (uint8_t i = 0; i < rf.known_devices_length; i++) {
        if (i == 0 || rf.known_devices[i].age <= MAX_AGE) {
            if (write != i) rf.known_devices[write] = rf.known_devices[i];
            write++;
        }
    }
    rf.known_devices_length = write;
}

static void age_out_known_devices(NanoMesh &rf, uint8_t next_hop_id) {
    for (uint8_t i = 1; i < rf.known_devices_length; i++) {
        if (rf.known_devices[i].next_hop_id == next_hop_id) {
            rf.known_devices[i].age = MAX_AGE - 10;
        }
    }
}

static uint32_t get_millis() {
#ifdef ARDUINO
    return millis();
#else
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
#endif
}

static uint8_t crc8(const uint8_t *data, uint16_t length);
static uint16_t crc16(const uint8_t *data, uint16_t length);

static uint16_t decode_payload_size(uint8_t raw) {
    return raw == 0 ? MULTIPART_PAYLOAD_LENGTH : raw;
}

static uint8_t encode_payload_size(uint16_t length) {
    return length == MULTIPART_PAYLOAD_LENGTH ? 0 : (uint8_t)length;
}

static uint8_t trailer_length(uint8_t flags) {
    uint8_t mode = flags & 0x03;
    if (mode == Message::Crc8) return 1;
    if (mode == Message::Crc16) return 2;
    return 0;
}

static bool verify_crc(uint8_t flags, const uint8_t *payload, uint16_t length,
                       const uint8_t *trailer) {
    uint8_t mode = flags & 0x03;
    if (mode == Message::Crc8) return crc8(payload, length) == trailer[0];
    if (mode == Message::Crc16) {
        uint16_t expected = (uint16_t)trailer[0] | ((uint16_t)trailer[1] << 8);
        return crc16(payload, length) == expected;
    }
    return true;
}

static uint8_t write_trailer(uint8_t flags, const uint8_t *payload, uint16_t length,
                             uint8_t *dest) {
    uint8_t mode = flags & 0x03;
    if (mode == Message::Crc8) {
        dest[0] = crc8(payload, length);
        return 1;
    }
    if (mode == Message::Crc16) {
        uint16_t crc = crc16(payload, length);
        dest[0] = (uint8_t)(crc & 0xFF);
        dest[1] = (uint8_t)(crc >> 8);
        return 2;
    }
    return 0;
}

static bool slot_in_use(const MultipartMessageData &slot) {
    return slot.in_use;
}

static void slot_release(MultipartMessageData &slot) {
    slot.in_use = false;
    slot.offset = 0;
    slot.payload_length = 0;
}

void NanoMesh::init_send(SendRawMessageCallback callback) {
    send_cb = callback;
}

void NanoMesh::init_receive(ReceiveMessageCallback callback) {
    receive_cb = callback;
    memset(multipart_messages, 0, sizeof(multipart_messages));
#if !DISABLE_DUPLICATE_SUPPRESSION
    memset(seen_pairs, 0, sizeof(seen_pairs));
    seen_head = 0;
#endif
}

void NanoMesh::init_route(RouteNextHopCallback callback) {
    route_cb = callback;
}

void NanoMesh::init_debug(DebugEventCallback callback) {
    debug_cb = callback;
}

void NanoMesh::emit_debug(DebugEventType eventType, const uint8_t data[8]) {
    if (!debug_cb) return;
    uint8_t event_data[8];
    memcpy(event_data, data, 8);
    debug_cb(eventType, event_data);
}

#if !DISABLE_DUPLICATE_SUPPRESSION
bool NanoMesh::suppress_duplicate(const Message &out, uint32_t now) {
    uint16_t now16 = (uint16_t)now;
    for (uint8_t i = 0; i < DEDUP_PAIRS; i++) {
        SeenPair &pair = seen_pairs[i];
        if (pair.source_id == out.source_id &&
            pair.message_id == out.message_id &&
            (uint16_t)(now16 - pair.seen_ms) < DEDUP_WINDOW_MS) {
            uint8_t data[8] = {out.message_type, out.source_id,
                               out.destination_id, out.message_id,
                               (uint8_t)(out.payload_length & 0xFF),
                               (uint8_t)(out.payload_length >> 8), 0, 0};
            emit_debug(DebugDuplicateSuppressed, data);
            return true;
        }
    }
    seen_pairs[seen_head].source_id = out.source_id;
    seen_pairs[seen_head].message_id = out.message_id;
    seen_pairs[seen_head].seen_ms = now16;
    seen_head = (seen_head + 1) & (DEDUP_PAIRS - 1);
    return false;
}
#endif

void NanoMesh::raw_message_received(uint8_t *msg, uint8_t msg_length) {
    if (!receive_cb || !msg || msg_length == 0 || msg_length > 32) {
        uint8_t data[8] = {1, msg_length};
        if (msg) {
            data[2] = msg[0];
            if (msg_length > 1) data[3] = msg[1];
            if (msg_length > 2) data[4] = msg[2];
            if (msg_length > 3) data[5] = msg[3];
        }
        emit_debug(DebugInvalidFrame, data);
        return;
    }

    {
        uint8_t data[8] = {msg_length};
        uint8_t copy = msg_length < 7 ? msg_length : 7;
        memcpy(&data[1], msg, copy);
        emit_debug(DebugRawReceived, data);
    }

    uint32_t now = get_millis();
    for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
        MultipartMessageData &slot = multipart_messages[i];
        if (slot_in_use(slot) &&
            (uint32_t)(now - slot.timestamp) >= MULTIPART_RECEIVE_TIMEOUT) {
            uint8_t data[8] = {slot.message_type, slot.source_id,
                               slot.destination_id, slot.message_id,
                               (uint8_t)(slot.payload_length & 0xFF),
                               (uint8_t)(slot.payload_length >> 8), i};
            emit_debug(DebugMultipartTimeout, data);
            slot_release(slot);
        }
    }

    uint8_t type = msg[0];

    if (type == Message::StandaloneMesh || type == Message::MultipartMeshHead ||
        type == Message::MultipartMeshTail) {
        uint8_t header_length = (type == Message::MultipartMeshTail) ? 7 : 8;
        if (msg_length < header_length) return;

        uint8_t recipient_id = msg[3];
        uint8_t next_hop_id = msg[4];
        uint8_t ttl = msg[5];
        if (recipient_id == 255 || next_hop_id == 255) return;
        if (ttl == 0 || ttl > MESH_TTL) return;

        uint8_t flags = 0;
        uint16_t payload_size = 0;
        uint8_t mesh_trailer_len = 0;
        if (type == Message::StandaloneMesh) {
            flags = msg[7];
            payload_size = decode_payload_size(msg[6]);
            mesh_trailer_len = trailer_length(flags);
            if (payload_size > (uint16_t)(24 - mesh_trailer_len)) return;
            if (msg_length < (uint16_t)(8 + payload_size + mesh_trailer_len)) return;
            if (!verify_crc(flags, &msg[8], payload_size, &msg[8 + payload_size])) {
                uint8_t data[8] = {type, msg[1], recipient_id, msg[2],
                                   (uint8_t)(payload_size & 0xFF),
                                   (uint8_t)(payload_size >> 8), flags, 0};
                emit_debug(DebugCrcError, data);
                return;
            }
        } else if (type == Message::MultipartMeshHead) {
            payload_size = decode_payload_size(msg[6]);
            uint8_t head_chunk = payload_size < 24 ? payload_size : 24;
            if (msg_length < (uint16_t)(8 + head_chunk)) return;
        }

        if (next_hop_id != local_address) return;

        if (recipient_id != local_address) {
            relay_mesh_frame(msg, msg_length);
            return;
        }

        if (type == Message::StandaloneMesh) {
            Message out;
            out.message_id = msg[2];
            out.destination_id = recipient_id;
            out.source_id = msg[1];
            out.message_type = type;
            out.message_flags = flags;
            out.payload_length = payload_size;
            out.payload = &msg[8];
            out.next_hop_id = next_hop_id;
            out.ttl = ttl;
#if !DISABLE_DUPLICATE_SUPPRESSION
            if (suppress_duplicate(out, now)) return;
#endif
            receive_cb(out);
            uint8_t data[8] = {type, msg[1], recipient_id, msg[2],
                               (uint8_t)(payload_size & 0xFF),
                               (uint8_t)(payload_size >> 8), flags, ttl};
            emit_debug(DebugMeshReceived, data);
            return;
        }

        if (type == Message::MultipartMeshHead) {
#if MULTIPART_MESSAGES_LENGTH == 0
            uint8_t data[8] = {type, msg[1], recipient_id, msg[2],
                               (uint8_t)(payload_size & 0xFF),
                               (uint8_t)(payload_size >> 8), msg[7], ttl};
            emit_debug(DebugMultipartMessageNotSupported, data);
            return;
#endif
            uint8_t head_chunk = payload_size < 24 ? payload_size : 24;

            MultipartMessageData *slot = nullptr;
            for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
                MultipartMessageData &candidate = multipart_messages[i];
                if (slot_in_use(candidate) &&
                    candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                    slot = &candidate;
                    break;
                }
            }
            if (!slot) {
                for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
                    if (!slot_in_use(multipart_messages[i])) {
                        slot = &multipart_messages[i];
                        break;
                    }
                }
            }
            if (!slot) return;

            slot->in_use = true;
            slot->timestamp = now;
            slot->payload_length = payload_size;
            slot->last_part_index = 0;
            slot->offset = head_chunk;
            slot->message_id = msg[2];
            slot->source_id = msg[1];
            slot->message_flags = msg[7];
            slot->destination_id = recipient_id;
            slot->message_type = type;
            slot->next_part_index = 1;
            slot->ttl = ttl;
            memcpy(slot->payload, &msg[8], head_chunk);
            return;
        }

#if MULTIPART_MESSAGES_LENGTH == 0
        {
            uint8_t data[8] = {type, msg[1], msg[3], msg[2], 0, 0, msg[6], msg[5]};
            emit_debug(DebugMultipartMessageNotSupported, data);
            return;
        }
#endif
        MultipartMessageData *slot = nullptr;
        for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
            MultipartMessageData &candidate = multipart_messages[i];
            if (slot_in_use(candidate) &&
                candidate.message_type == Message::MultipartMeshHead &&
                candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) return;

        if (slot->destination_id != recipient_id) {
            slot_release(*slot);
            return;
        }

        uint8_t part = msg[6] >> 4;
        uint8_t last = msg[6] & 0x0F;
        if (part == 0 || last == 0) return;
        if (part != slot->next_part_index) return;
        if (slot->last_part_index != 0 && slot->last_part_index != last) {
            slot_release(*slot);
            return;
        }
        slot->last_part_index = last;
        if (part > last || slot->offset > slot->payload_length) {
            slot_release(*slot);
            return;
        }

        uint16_t remaining = (uint16_t)slot->payload_length - slot->offset;
        uint8_t trailer_len = trailer_length(slot->message_flags);

        if (part < last) {
            if (remaining < 25 || msg_length < 7 + 25) {
                slot_release(*slot);
                return;
            }
            memcpy(slot->payload + slot->offset, &msg[7], 25);
            slot->offset += 25;
            slot->next_part_index++;
            return;
        }

        if (remaining > (uint16_t)(25 - trailer_len)) {
            slot_release(*slot);
            return;
        }
        uint16_t needed = (uint16_t)(7 + remaining + trailer_len);
        if (msg_length < needed) {
            slot_release(*slot);
            return;
        }
        if (remaining > 0) {
            memcpy(slot->payload + slot->offset, &msg[7], remaining);
        }
        if (!verify_crc(slot->message_flags, slot->payload, slot->payload_length,
                        &msg[7 + remaining])) {
            uint8_t data[8] = {Message::MultipartMeshTail, slot->source_id,
                               slot->destination_id, slot->message_id,
                               (uint8_t)(slot->payload_length & 0xFF),
                               (uint8_t)(slot->payload_length >> 8),
                               slot->message_flags, part};
            emit_debug(DebugCrcError, data);
            slot_release(*slot);
            return;
        }

        Message out;
        out.message_id = slot->message_id;
        out.destination_id = slot->destination_id;
        out.source_id = slot->source_id;
        out.message_type = slot->message_type;
        out.message_flags = slot->message_flags;
        out.payload_length = slot->payload_length;
        out.payload = slot->payload;
        out.next_hop_id = local_address;
        out.ttl = slot->ttl;
#if !DISABLE_DUPLICATE_SUPPRESSION
        if (suppress_duplicate(out, now)) {
            slot_release(*slot);
            return;
        }
#endif
        receive_cb(out);
        {
            uint8_t data[8] = {slot->message_type, slot->source_id,
                               slot->destination_id, slot->message_id,
                               (uint8_t)(slot->payload_length & 0xFF),
                               (uint8_t)(slot->payload_length >> 8),
                               slot->message_flags, slot->ttl};
            emit_debug(DebugMultipartReceived, data);
        }
        slot_release(*slot);
        return;
    }

    if (type == Message::StandaloneUnicast || type == Message::StandaloneBroadcast) {
        if (msg_length < 6) return;
        uint8_t flags = msg[5];
        uint16_t payload_size = decode_payload_size(msg[3]);
        uint8_t trailer_len = trailer_length(flags);

        if (type == Message::StandaloneUnicast && msg[4] != local_address) return;
        if (payload_size > (uint16_t)(26 - trailer_len)) return;
        if (msg_length < (uint16_t)(6 + payload_size + trailer_len)) return;
        if (!verify_crc(flags, &msg[6], payload_size, &msg[6 + payload_size])) {
            uint8_t data[8] = {type, msg[1], msg[4], msg[2],
                               (uint8_t)(payload_size & 0xFF),
                               (uint8_t)(payload_size >> 8), flags, 0};
            emit_debug(DebugCrcError, data);
            return;
        }

        Message out;
        out.message_id = msg[2];
        out.destination_id = msg[4];
        out.source_id = msg[1];
        out.message_type = type;
        out.message_flags = flags;
        out.payload_length = payload_size;
        out.payload = &msg[6];
        out.next_hop_id = local_address;
        out.ttl = 0;
#if !DISABLE_DUPLICATE_SUPPRESSION
        if (suppress_duplicate(out, now)) return;
#endif
        receive_cb(out);
        uint8_t data[8] = {type, msg[1], msg[4], msg[2],
                           (uint8_t)(payload_size & 0xFF),
                           (uint8_t)(payload_size >> 8), flags, 0};
        emit_debug(DebugStandaloneReceived, data);
        return;
    }

    if (type == Message::MultipartUnicastHead || type == Message::MultipartBroadcastHead) {
        if (msg_length < 6) return;
        uint16_t payload_size = decode_payload_size(msg[3]);
        uint8_t head_chunk = payload_size < 26 ? payload_size : 26;

        if (type == Message::MultipartUnicastHead && msg[4] != local_address) return;
        if (msg_length < (uint16_t)(6 + head_chunk)) return;
#if MULTIPART_MESSAGES_LENGTH == 0
        uint8_t data[8] = {type, msg[1], msg[4], msg[2],
                           (uint8_t)(payload_size & 0xFF),
                           (uint8_t)(payload_size >> 8), msg[5], 0};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
#endif

        MultipartMessageData *slot = nullptr;
        for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
            MultipartMessageData &candidate = multipart_messages[i];
            if (slot_in_use(candidate) &&
                candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
                if (!slot_in_use(multipart_messages[i])) {
                    slot = &multipart_messages[i];
                    break;
                }
            }
        }
        if (!slot) return;

        slot->in_use = true;
        slot->timestamp = now;
        slot->payload_length = payload_size;
        slot->last_part_index = 0;
        slot->offset = head_chunk;
        slot->message_id = msg[2];
        slot->source_id = msg[1];
        slot->message_flags = msg[5];
        slot->destination_id = msg[4];
        slot->message_type = type;
        slot->next_part_index = 1;
        slot->ttl = 0;
        memcpy(slot->payload, &msg[6], head_chunk);
        return;
    }

    if (type == Message::MultipartUnicastTail || type == Message::MultipartBroadcastTail) {
        if (msg_length < 4) return;
#if MULTIPART_MESSAGES_LENGTH == 0
        uint8_t data[8] = {type, msg[1], 0, msg[2], 0, 0, msg[3], 0};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
#endif

        MultipartMessageData *slot = nullptr;
        for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
            MultipartMessageData &candidate = multipart_messages[i];
            if (slot_in_use(candidate) &&
                (candidate.message_type == Message::MultipartUnicastHead ||
                 candidate.message_type == Message::MultipartBroadcastHead) &&
                candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) return;

        bool tail_broadcast = (type == Message::MultipartBroadcastTail);
        bool head_broadcast = (slot->message_type == Message::MultipartBroadcastHead);
        if (tail_broadcast != head_broadcast) return;

        uint8_t part = msg[3] >> 4;
        uint8_t last = msg[3] & 0x0F;
        if (part == 0 || last == 0) return;
        if (part != slot->next_part_index) return;
        if (slot->last_part_index != 0 && slot->last_part_index != last) {
            slot_release(*slot);
            return;
        }
        slot->last_part_index = last;
        if (part > last || slot->offset > slot->payload_length) {
            slot_release(*slot);
            return;
        }

        uint16_t remaining = (uint16_t)slot->payload_length - slot->offset;
        uint8_t trailer_len = trailer_length(slot->message_flags);

        if (part < last) {
            if (remaining < 28 || msg_length < 4 + 28) {
                slot_release(*slot);
                return;
            }
            memcpy(slot->payload + slot->offset, &msg[4], 28);
            slot->offset += 28;
            slot->next_part_index++;
            return;
        }

        if (remaining > (uint16_t)(28 - trailer_len)) {
            slot_release(*slot);
            return;
        }
        uint16_t needed = (uint16_t)4 + remaining + trailer_len;
        if (msg_length < needed) {
            slot_release(*slot);
            return;
        }
        if (remaining > 0) {
            memcpy(slot->payload + slot->offset, &msg[4], remaining);
        }
        if (!verify_crc(slot->message_flags, slot->payload, slot->payload_length,
                        &msg[4 + remaining])) {
            uint8_t data[8] = {type, slot->source_id, slot->destination_id,
                               slot->message_id,
                               (uint8_t)(slot->payload_length & 0xFF),
                               (uint8_t)(slot->payload_length >> 8),
                               slot->message_flags, part};
            emit_debug(DebugCrcError, data);
            slot_release(*slot);
            return;
        }

        Message out;
        out.message_id = slot->message_id;
        out.destination_id = slot->destination_id;
        out.source_id = slot->source_id;
        out.message_type = slot->message_type;
        out.message_flags = slot->message_flags;
        out.payload_length = slot->payload_length;
        out.payload = slot->payload;
        out.next_hop_id = local_address;
        out.ttl = 0;
#if !DISABLE_DUPLICATE_SUPPRESSION
        if (suppress_duplicate(out, now)) {
            slot_release(*slot);
            return;
        }
#endif
        receive_cb(out);
        {
            uint8_t data[8] = {slot->message_type, slot->source_id,
                               slot->destination_id, slot->message_id,
                               (uint8_t)(slot->payload_length & 0xFF),
                               (uint8_t)(slot->payload_length >> 8),
                               slot->message_flags, 0};
            emit_debug(DebugMultipartReceived, data);
        }
        slot_release(*slot);
        return;
    }

    if (type == Message::AdvertiseKnownDevices) {
        if (msg_length < 4) return;
        if (msg[1] == local_address) return;
        uint8_t count = msg[3];
        if (count > MESH_ADVERTISE_PAIRS_PER_FRAME) return;
        if (msg_length != (uint8_t)(4 + count * 2)) return;
        merge_known_devices(&msg[4], count, msg[1]);
        return;
    }

    if (type == Message::AdvertiseKnownDevicesHead) {
        if (msg_length < 4) return;
        if (msg[1] == local_address) return;
        uint8_t count = msg[3];
        if (count < 1 || count > KNOWN_DEVICES_LENGTH) return;
        uint8_t data_length = (uint8_t)(msg_length - 4);
        if (data_length & 1) return;
        if (data_length / 2 > count) return;
#if MULTIPART_MESSAGES_LENGTH == 0
        uint8_t data[8] = {type, msg[1], 255, msg[2], count,
                           (uint8_t)data_length, 0, 0};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
#endif

        MultipartMessageData *slot = nullptr;
        for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
            MultipartMessageData &candidate = multipart_messages[i];
            if (slot_in_use(candidate) &&
                candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
                if (!slot_in_use(multipart_messages[i])) {
                    slot = &multipart_messages[i];
                    break;
                }
            }
        }
        if (!slot) return;

        slot->in_use = true;
        slot->timestamp = now;
        slot->payload_length = count;
        slot->last_part_index = 0;
        slot->offset = data_length;
        slot->message_id = msg[2];
        slot->source_id = msg[1];
        slot->message_flags = 0;
        slot->destination_id = 255;
        slot->message_type = Message::AdvertiseKnownDevicesHead;
        slot->next_part_index = 1;
        slot->ttl = 0;
        if (data_length > 0) memcpy(slot->payload, &msg[4], data_length);
        return;
    }

    if (type == Message::AdvertiseKnownDevicesTail) {
        if (msg_length < 4) return;
        if (msg[1] == local_address) return;
#if MULTIPART_MESSAGES_LENGTH == 0
        uint8_t data[8] = {type, msg[1], 255, msg[2], 0, 0, msg[3], 0};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
#endif

        MultipartMessageData *slot = nullptr;
        for (uint8_t i = 0; i < MULTIPART_MESSAGES_LENGTH; i++) {
            MultipartMessageData &candidate = multipart_messages[i];
            if (slot_in_use(candidate) &&
                candidate.message_type == Message::AdvertiseKnownDevicesHead &&
                candidate.source_id == msg[1] && candidate.message_id == msg[2]) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) return;

        uint8_t part = msg[3] >> 4;
        uint8_t last = msg[3] & 0x0F;
        if (part == 0 || last == 0) return;
        if (part != slot->next_part_index) return;
        if (slot->last_part_index != 0 && slot->last_part_index != last) {
            slot_release(*slot);
            return;
        }
        slot->last_part_index = last;
        if (part > last) {
            slot_release(*slot);
            return;
        }

        uint16_t total_bytes = (uint16_t)slot->payload_length * 2;
        uint8_t data_length = (uint8_t)(msg_length - 4);

        if (part == last) {
            if (data_length < 1) return;
            uint8_t pair_bytes = data_length - 1;
            if (pair_bytes & 1) return;
            if ((uint16_t)(slot->offset + pair_bytes) != total_bytes) {
                slot_release(*slot);
                return;
            }
            if (pair_bytes > 0) {
                memcpy(slot->payload + slot->offset, &msg[4], pair_bytes);
            }
            if (crc8(slot->payload, (uint8_t)total_bytes) != msg[4 + pair_bytes]) {
                uint8_t data[8] = {Message::AdvertiseKnownDevicesTail,
                                   slot->source_id, slot->destination_id,
                                   slot->message_id,
                                   (uint8_t)(total_bytes & 0xFF),
                                   (uint8_t)(total_bytes >> 8), 0, part};
                emit_debug(DebugCrcError, data);
                slot_release(*slot);
                return;
            }
            merge_known_devices(slot->payload, slot->payload_length, slot->source_id);
            slot_release(*slot);
            return;
        }

        if (data_length & 1) return;
        if ((uint16_t)(slot->offset + data_length) > total_bytes) {
            slot_release(*slot);
            return;
        }
        if (data_length > 0) {
            memcpy(slot->payload + slot->offset, &msg[4], data_length);
        }
        slot->offset += data_length;
        slot->next_part_index++;
    }
}

void NanoMesh::send_unicast(uint8_t destination_id, uint8_t flags,
                         uint8_t *payload, uint16_t length) {
    Message msg = {};
    msg.destination_id = destination_id;
    msg.message_type = Message::StandaloneUnicast;
    msg.message_flags = flags;
    msg.payload_length = length;
    msg.payload = payload;
    send_message(msg);
}

void NanoMesh::send_broadcast(uint8_t flags, uint8_t *payload, uint16_t length) {
    Message msg = {};
    msg.destination_id = 255;
    msg.message_type = Message::StandaloneBroadcast;
    msg.message_flags = flags;
    msg.payload_length = length;
    msg.payload = payload;
    send_message(msg);
}

uint8_t NanoMesh::get_next_hop(uint8_t destination_id) {
    for (uint8_t i = 0; i < known_devices_length; i++) {
        if (known_devices[i].device_id == destination_id) {
            return known_devices[i].next_hop_id;
        }
    }
    return 255;
}

uint8_t NanoMesh::resolve_next_hop(uint8_t recipient_id) {
    uint8_t hop = route_cb ? route_cb(recipient_id)
                           : get_next_hop(recipient_id);
    if (hop == 255 || hop == local_address) return 255;
    return hop;
}

void NanoMesh::relay_mesh_frame(const uint8_t *msg, uint8_t msg_length) {
    if (!send_cb) return;
    uint8_t ttl = msg[5];
    if (ttl <= 1) return;
    uint8_t hop = resolve_next_hop(msg[3]);
    if (hop == 255) return;

    uint8_t frame[32];
    memcpy(frame, msg, msg_length);
    frame[4] = hop;
    frame[5] = (uint8_t)(ttl - 1);
    send_cb(frame, msg_length);
    uint8_t data[8] = {msg[0], msg[1], msg[3], hop, (uint8_t)(ttl - 1),
                       msg_length, msg[2], msg[6]};
    emit_debug(DebugMeshRelayed, data);
}

void NanoMesh::send_mesh(uint8_t destination_id, uint8_t flags,
                      uint8_t *payload, uint16_t length, uint8_t ttl) {
    if (!send_cb) return;
    if (destination_id == 255 || destination_id == local_address) return;
    if (ttl == 0 || ttl > MESH_TTL) return;
    if (!payload || length == 0 || length > MULTIPART_PAYLOAD_LENGTH) return;
    uint8_t next_hop_id = resolve_next_hop(destination_id);
    if (next_hop_id == 255) return;

    uint8_t trailer_len = trailer_length(flags);
#if MULTIPART_MESSAGES_LENGTH == 0
    if (length > (uint16_t)(24 - trailer_len)) {
        uint8_t data[8] = {Message::MultipartMeshHead, local_address,
                           destination_id, next_message_id,
                           (uint8_t)(length & 0xFF), (uint8_t)(length >> 8),
                           flags, ttl};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
    }
#endif
    uint8_t message_id = next_message_id++;
    uint8_t frame[32];
    {
        uint8_t type = length <= (uint16_t)(24 - trailer_len)
                           ? Message::StandaloneMesh
                           : Message::MultipartMeshHead;
        uint8_t data[8] = {type, local_address, destination_id, message_id,
                           (uint8_t)(length & 0xFF), (uint8_t)(length >> 8),
                           flags, ttl};
        emit_debug(DebugMessageSent, data);
    }

    if (length <= (uint16_t)(24 - trailer_len)) {
        memset(frame, 0, sizeof(frame));
        frame[0] = Message::StandaloneMesh;
        frame[1] = local_address;
        frame[2] = message_id;
        frame[3] = destination_id;
        frame[4] = next_hop_id;
        frame[5] = ttl;
        frame[6] = encode_payload_size(length);
        frame[7] = flags;
        memcpy(&frame[8], payload, length);
        write_trailer(flags, payload, length, &frame[8 + length]);
        send_cb(frame, (uint8_t)(8 + length + trailer_len));
        return;
    }

    uint8_t head_chunk = length < 24 ? (uint8_t)length : 24;
    uint16_t remaining = length - head_chunk;
    uint8_t last_part_index = (uint8_t)((remaining + trailer_len + 24) / 25);
    if (last_part_index == 0 || last_part_index > 15) return;

    memset(frame, 0, sizeof(frame));
    frame[0] = Message::MultipartMeshHead;
    frame[1] = local_address;
    frame[2] = message_id;
    frame[3] = destination_id;
    frame[4] = next_hop_id;
    frame[5] = ttl;
    frame[6] = encode_payload_size(length);
    frame[7] = flags;
    memcpy(&frame[8], payload, head_chunk);
    send_cb(frame, (uint8_t)(8 + head_chunk));

    uint16_t offset = head_chunk;
    for (uint8_t part = 1; part <= last_part_index; part++) {
        uint16_t left = (uint16_t)(length - offset);
        uint16_t max_chunk =
            (part == last_part_index) ? (uint16_t)(25 - trailer_len) : 25;
        uint16_t chunk = left > max_chunk ? max_chunk : left;

        memset(frame, 0, sizeof(frame));
        frame[0] = Message::MultipartMeshTail;
        frame[1] = local_address;
        frame[2] = message_id;
        frame[3] = destination_id;
        frame[4] = next_hop_id;
        frame[5] = ttl;
        frame[6] = (uint8_t)((part << 4) | last_part_index);
        if (chunk > 0) memcpy(&frame[7], payload + offset, chunk);
        uint8_t frame_length = (uint8_t)(7 + chunk);
        if (part == last_part_index) {
            write_trailer(flags, payload, length, &frame[7 + chunk]);
            frame_length = (uint8_t)(frame_length + trailer_len);
        }
        send_cb(frame, frame_length);
        offset += chunk;
    }
}

void NanoMesh::merge_known_devices(const uint8_t *pairs, uint8_t count, uint8_t source_id) {
    age_out_known_devices(*this, source_id);
    for (uint8_t i = 0; i < count; i++) {
        uint8_t device_id = pairs[i * 2];
        uint8_t distance = pairs[i * 2 + 1];
        if (distance >= MESH_TTL) continue;
        uint8_t candidate = distance + 1;
        if (device_id == local_address || device_id == 255) continue;

        uint8_t found = 0xFF;
        for (uint8_t j = 0; j < known_devices_length; j++) {
            if (known_devices[j].device_id == device_id) {
                found = j;
                break;
            }
        }
        if (found != 0xFF) {
            known_devices[found].age = 0;
            if (candidate <= known_devices[found].distance) {
                known_devices[found].distance = candidate;
                known_devices[found].next_hop_id = source_id;
            }
            continue;
        }

        if (known_devices_length < KNOWN_DEVICES_LENGTH) {
            known_devices[known_devices_length].device_id = device_id;
            known_devices[known_devices_length].distance = candidate;
            known_devices[known_devices_length].next_hop_id = source_id;
            known_devices[known_devices_length].age = 0;
            known_devices_length++;
            continue;
        }

        uint8_t worst = 0;
        for (uint8_t j = 1; j < known_devices_length; j++) {
            if (known_devices[j].distance > known_devices[worst].distance) {
                worst = j;
            }
        }
        if (candidate < known_devices[worst].distance) {
            known_devices[worst].device_id = device_id;
            known_devices[worst].distance = candidate;
            known_devices[worst].next_hop_id = source_id;
            known_devices[worst].age = 0;
        }
    }
    uint8_t data[8] = {count, known_devices_length};
    emit_debug(DebugKnownDevicesMerged, data);
}

void NanoMesh::tick() {
    uint32_t now = get_millis();
    if (!timer_started) {
        timer_started = true;
        last_age_increment = now;
        last_auto_advertise = now;
        return;
    }
    if (enable_auto_advertise &&
        (uint32_t)(now - last_auto_advertise) >=
            (uint32_t)(AUTO_ADVERTISE_INTERVAL * 1000UL)) {
        last_auto_advertise = now;
        advertise();
    }
    uint32_t elapsed = (uint32_t)(now - last_age_increment);
    if (elapsed < AGE_INCREMENT_INTERVAL) return;
    last_age_increment = now;
    uint32_t seconds = (elapsed + 500) / 1000;
    if (seconds > 255) seconds = 255;
    for (uint8_t i = 0; i < known_devices_length; i++) {
        if (known_devices[i].device_id == local_address) continue;
        uint16_t next = (uint16_t)known_devices[i].age + seconds;
        known_devices[i].age = next > 255 ? 255 : (uint8_t)next;
    }
    remove_expired_known_devices(*this);
}

void NanoMesh::advertise() {
    if (!send_cb) return;

    uint8_t limit = known_devices_length > KNOWN_DEVICES_LENGTH
                        ? KNOWN_DEVICES_LENGTH
                        : known_devices_length;
#if MULTIPART_MESSAGES_LENGTH == 0
    if (limit > MESH_ADVERTISE_PAIRS_PER_FRAME) {
        uint8_t count = 0;
        for (uint8_t i = 0; i < limit; i++) {
            if (known_devices[i].age <= ADVERTISE_MAX_AGE) count++;
        }
        if (count > MESH_ADVERTISE_PAIRS_PER_FRAME) {
            uint8_t data[8] = {Message::AdvertiseKnownDevicesHead,
                               local_address, 255, next_message_id, count,
                               0, 0, 0};
            emit_debug(DebugMultipartMessageNotSupported, data);
            return;
        }
    }
#endif
    uint8_t count = 0;
    uint8_t pairs[KNOWN_DEVICES_LENGTH * 2];
    for (uint8_t i = 0; i < limit; i++) {
        if (known_devices[i].age > ADVERTISE_MAX_AGE) continue;
        pairs[count * 2] = known_devices[i].device_id;
        pairs[count * 2 + 1] = known_devices[i].distance;
        count++;
    }

    uint8_t frame[32];
    uint8_t message_id = next_message_id++;
    {
        uint8_t type = count <= MESH_ADVERTISE_PAIRS_PER_FRAME
                           ? Message::AdvertiseKnownDevices
                           : Message::AdvertiseKnownDevicesHead;
        uint8_t data[8] = {type, local_address, 255, message_id, count, 0, 0, 0};
        emit_debug(DebugMessageSent, data);
    }

    if (count <= MESH_ADVERTISE_PAIRS_PER_FRAME) {
        memset(frame, 0, sizeof(frame));
        frame[0] = Message::AdvertiseKnownDevices;
        frame[1] = local_address;
        frame[2] = message_id;
        frame[3] = count;
        if (count > 0) memcpy(&frame[4], pairs, count * 2);
        send_cb(frame, (uint8_t)(4 + count * 2));
        return;
    }

    uint8_t head_pairs = MESH_ADVERTISE_PAIRS_PER_FRAME;
    uint8_t offset = head_pairs;
    uint8_t remaining = count - head_pairs;
    uint8_t last_part_index = (uint8_t)((remaining + MESH_ADVERTISE_PAIRS_PER_FRAME) /
                                        MESH_ADVERTISE_PAIRS_PER_FRAME);

    memset(frame, 0, sizeof(frame));
    frame[0] = Message::AdvertiseKnownDevicesHead;
    frame[1] = local_address;
    frame[2] = message_id;
    frame[3] = count;
    memcpy(&frame[4], pairs, head_pairs * 2);
    send_cb(frame, (uint8_t)(4 + head_pairs * 2));

    for (uint8_t part = 1; part <= last_part_index; part++) {
        uint8_t chunk = count - offset;
        uint8_t max_chunk = (part == last_part_index)
                                ? MESH_ADVERTISE_PAIRS_PER_FRAME - 1
                                : MESH_ADVERTISE_PAIRS_PER_FRAME;
        if (chunk > max_chunk) chunk = max_chunk;

        memset(frame, 0, sizeof(frame));
        frame[0] = Message::AdvertiseKnownDevicesTail;
        frame[1] = local_address;
        frame[2] = message_id;
        frame[3] = (uint8_t)((part << 4) | last_part_index);
        if (chunk > 0) memcpy(&frame[4], &pairs[offset * 2], chunk * 2);
        uint8_t length = (uint8_t)(4 + chunk * 2);
        if (part == last_part_index) {
            frame[length++] = crc8(pairs, (uint8_t)(count * 2));
        }
        send_cb(frame, length);
        offset += chunk;
    }
}

void NanoMesh::send_message(Message msg) {
    if (!send_cb) return;
    if (msg.payload_length == 0 || msg.payload_length > MULTIPART_PAYLOAD_LENGTH) return;
    if (!msg.payload) return;

    msg.message_id = next_message_id++;

    bool broadcast = (msg.message_type == Message::StandaloneBroadcast ||
                      msg.message_type == Message::MultipartBroadcastHead ||
                      msg.message_type == Message::MultipartBroadcastTail ||
                      msg.destination_id == 255);
    uint8_t single_type = broadcast ? Message::StandaloneBroadcast : Message::StandaloneUnicast;
    uint8_t head_type = broadcast ? Message::MultipartBroadcastHead : Message::MultipartUnicastHead;
    uint8_t tail_type = broadcast ? Message::MultipartBroadcastTail : Message::MultipartUnicastTail;
    uint8_t recipient = broadcast ? 255 : msg.destination_id;
#if MULTIPART_MESSAGES_LENGTH == 0
    if (msg.payload_length >
        (uint16_t)(26 - trailer_length(msg.message_flags))) {
        uint8_t data[8] = {head_type, local_address, recipient, msg.message_id,
                           (uint8_t)(msg.payload_length & 0xFF),
                           (uint8_t)(msg.payload_length >> 8),
                           msg.message_flags, 0};
        emit_debug(DebugMultipartMessageNotSupported, data);
        return;
    }
#endif
    {
        uint8_t type = (msg.payload_length <=
                        (uint16_t)(26 - trailer_length(msg.message_flags)))
                           ? single_type
                           : head_type;
        uint8_t data[8] = {type, local_address, recipient, msg.message_id,
                           (uint8_t)(msg.payload_length & 0xFF),
                           (uint8_t)(msg.payload_length >> 8),
                           msg.message_flags, 0};
        emit_debug(DebugMessageSent, data);
    }

    uint8_t frame[32];
    uint8_t crc_mode = msg.message_flags & 0x03;
    uint8_t trailer_length = (crc_mode == Message::Crc8) ? 1 :
                             (crc_mode == Message::Crc16) ? 2 : 0;

    auto write_trailer = [&](uint8_t *dest) {
        if (crc_mode == Message::Crc8) {
            dest[0] = crc8(msg.payload, msg.payload_length);
        } else if (crc_mode == Message::Crc16) {
            uint16_t crc = crc16(msg.payload, msg.payload_length);
            dest[0] = (uint8_t)(crc & 0xFF);
            dest[1] = (uint8_t)(crc >> 8);
        }
    };

    if (msg.payload_length <= 26 - trailer_length) {
        memset(frame, 0, sizeof(frame));
        frame[0] = single_type;
        frame[1] = local_address;
        frame[2] = msg.message_id;
        frame[3] = encode_payload_size(msg.payload_length);
        frame[4] = recipient;
        frame[5] = msg.message_flags;
        if (msg.payload_length > 0) {
            memcpy(&frame[6], msg.payload, msg.payload_length);
        }
        write_trailer(&frame[6 + msg.payload_length]);
        send_cb(frame, 6 + msg.payload_length + trailer_length);
        return;
    }

    uint8_t head_chunk = (msg.payload_length < 26) ? msg.payload_length : 26;
    uint16_t remaining = msg.payload_length - head_chunk;
    uint8_t last_part_index = (remaining + trailer_length + 27) / 28;

    memset(frame, 0, sizeof(frame));
    frame[0] = head_type;
    frame[1] = local_address;
    frame[2] = msg.message_id;
    frame[3] = encode_payload_size(msg.payload_length);
    frame[4] = recipient;
    frame[5] = msg.message_flags;
    if (head_chunk > 0) {
        memcpy(&frame[6], msg.payload, head_chunk);
    }
    send_cb(frame, 6 + head_chunk);

    uint16_t offset = head_chunk;
    for (uint8_t part = 1; part <= last_part_index; part++) {
        uint16_t chunk = msg.payload_length - offset;
        if (chunk > 28) chunk = 28;

        memset(frame, 0, sizeof(frame));
        frame[0] = tail_type;
        frame[1] = local_address;
        frame[2] = msg.message_id;
        frame[3] = (uint8_t)((part << 4) | last_part_index);
        if (chunk > 0) {
            memcpy(&frame[4], msg.payload + offset, chunk);
        }
        uint8_t tail_length = 4 + chunk;
        if (part == last_part_index) {
            write_trailer(&frame[4 + chunk]);
            tail_length += trailer_length;
        }
        send_cb(frame, tail_length);

        offset += chunk;
    }
}

#define CRC8_INIT 0x00
#define CRC8_POLY 0x07

static uint8_t crc8(const uint8_t *data, uint16_t length) {
    uint8_t crc = CRC8_INIT;
    for (uint16_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (crc << 1) ^ CRC8_POLY : (crc << 1);
        }
    }
    return crc;
}

#define CRC16_INIT 0xFFFF
#define CRC16_POLY 0x1021

static uint16_t crc16(const uint8_t *data, uint16_t length) {
    uint16_t crc = CRC16_INIT;
    for (uint16_t i = 0; i < length; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ CRC16_POLY : (crc << 1);
        }
    }
    return crc;
}
