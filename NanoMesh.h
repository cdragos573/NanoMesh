#ifndef NANOMESH_H
#define NANOMESH_H

#include <stdint.h>

#define MULTIPART_PAYLOAD_LENGTH 256
#define MULTIPART_MESSAGES_LENGTH 2
#define KNOWN_DEVICES_LENGTH 64
#define MESH_TTL 8
#define MESH_ADVERTISE_PAIRS_PER_FRAME 14
#define MAX_AGE 128
#define ADVERTISE_MAX_AGE 65
#define AUTO_ADVERTISE_INTERVAL 60
#ifndef DISABLE_DUPLICATE_SUPPRESSION
#define DISABLE_DUPLICATE_SUPPRESSION 0
#endif
#define DEDUP_PAIRS 8
#define DEDUP_WINDOW_MS 15000

class Message {
public:
    enum MessageType : uint8_t {
        StandaloneUnicast = 1,
        MultipartUnicastHead = 2,
        MultipartUnicastTail = 3,
        StandaloneBroadcast = 11,
        MultipartBroadcastHead = 12,
        MultipartBroadcastTail = 13,
        AdvertiseKnownDevices = 31,
        AdvertiseKnownDevicesHead = 32,
        AdvertiseKnownDevicesTail = 33,
        StandaloneMesh = 41,
        MultipartMeshHead = 42,
        MultipartMeshTail = 43,
    };

    enum MessageFlags : uint8_t {
        CrcNone = 0,
        Crc8 = 1,
        Crc16 = 2,
    };

    uint8_t message_id;
    uint8_t destination_id;
    uint8_t source_id;
    uint8_t message_type;
    uint8_t message_flags;
    uint16_t payload_length;
    uint8_t *payload;
    uint8_t next_hop_id;
    uint8_t ttl;
};

class MultipartMessageData {
public:
    uint32_t timestamp;
    uint8_t payload[MULTIPART_PAYLOAD_LENGTH];
    uint16_t payload_length;
    uint8_t last_part_index;
    uint16_t offset;
    uint8_t message_id;
    uint8_t source_id;
    uint8_t message_flags;
    uint8_t destination_id;
    uint8_t message_type;
    uint8_t next_part_index;
    uint8_t ttl;
    bool in_use;
};

#if !DISABLE_DUPLICATE_SUPPRESSION
struct SeenPair {
    uint8_t source_id;
    uint8_t message_id;
    uint16_t seen_ms;
};
#endif

struct KnownDevice {
    uint8_t device_id;
    uint8_t distance;
    uint8_t next_hop_id;
    uint8_t age;
};

class NanoMesh {
public:
    enum DebugEventType : uint8_t {
        DebugRawReceived = 1,
        DebugStandaloneReceived = 2,
        DebugMultipartReceived = 3,
        DebugMeshReceived = 4,
        DebugMessageSent = 5,
        DebugMeshRelayed = 6,
        DebugCrcError = 7,
        DebugMultipartTimeout = 8,
        DebugInvalidFrame = 9,
        DebugKnownDevicesMerged = 10,
        DebugMultipartMessageNotSupported = 11,
        DebugDuplicateSuppressed = 12,
    };

    typedef void (*SendRawMessageCallback)(uint8_t *msg, uint8_t msg_length);
    typedef void (*ReceiveMessageCallback)(Message msg);
    typedef uint8_t (*RouteNextHopCallback)(uint8_t recipient_id);
    typedef void (*DebugEventCallback)(DebugEventType eventType, uint8_t data[8]);

    KnownDevice known_devices[KNOWN_DEVICES_LENGTH] = {};
    uint8_t known_devices_length = 0;
    bool enable_auto_advertise = true;
    uint8_t local_address;

    explicit NanoMesh(uint8_t address = 0, bool enable_auto_advertise = true) : local_address(address), enable_auto_advertise(enable_auto_advertise) {
        known_devices[0].device_id = address;
        known_devices[0].distance = 0;
        known_devices[0].next_hop_id = address;
        known_devices_length = 1;
    }

    void init_send(SendRawMessageCallback callback);
    void init_receive(ReceiveMessageCallback callback);
    void init_route(RouteNextHopCallback callback);
    void init_debug(DebugEventCallback callback);
    void raw_message_received(uint8_t *msg, uint8_t msg_length);
    void send_message(Message msg);
    void send_unicast(uint8_t destination_id, uint8_t flags, uint8_t *payload,
                      uint16_t length);
    void send_broadcast(uint8_t flags, uint8_t *payload, uint16_t length);
    void send_mesh(uint8_t destination_id, uint8_t flags, uint8_t *payload,
                   uint16_t length, uint8_t ttl = MESH_TTL);
    void advertise();
    void tick();

private:
    void merge_known_devices(const uint8_t *pairs, uint8_t count, uint8_t source_id);
    uint8_t get_next_hop(uint8_t destination_id);
    uint8_t resolve_next_hop(uint8_t recipient_id);
    void relay_mesh_frame(const uint8_t *msg, uint8_t msg_length);
    void emit_debug(DebugEventType eventType, const uint8_t data[8]);
#if !DISABLE_DUPLICATE_SUPPRESSION
    bool suppress_duplicate(const Message &out, uint32_t now);
#endif

    SendRawMessageCallback send_cb = nullptr;
    ReceiveMessageCallback receive_cb = nullptr;
    RouteNextHopCallback route_cb = nullptr;
    DebugEventCallback debug_cb = nullptr;
    MultipartMessageData multipart_messages[MULTIPART_MESSAGES_LENGTH > 0 ? MULTIPART_MESSAGES_LENGTH : 1] = {};
#if !DISABLE_DUPLICATE_SUPPRESSION
    SeenPair seen_pairs[DEDUP_PAIRS] = {};
    uint8_t seen_head = 0;
#endif
    uint8_t next_message_id = 0;
    uint32_t last_age_increment = 0;
    uint32_t last_auto_advertise = 0;
    bool timer_started = false;
};

#endif
