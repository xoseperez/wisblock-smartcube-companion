#include <Arduino.h>
#include <bluefruit.h>

#include "config.h"
#include "bluetooth.h"
#include "utils.h"
#include "cube.h"
#include "qiyi.h"
#include "crypto.h"

extern uint8_t g_puzzle;

// ----------------------------------------------------------------------------
// Protocol
// ----------------------------------------------------------------------------

// Every message, both ways, is FE | length | content | CRC-16/MODBUS (little
// endian), where length counts the whole message. It is zero padded to a
// multiple of 16 bytes and then AES-128-ECB encrypted. The longest one is the
// state change: 94 bytes, 96 once padded.
#define QIYI_HEADER                 0xFE
#define QIYI_MESSAGE_MAX            96

// Cube to app opcodes (first byte of the content)
#define QIYI_OP_CUBE_HELLO          0x02
#define QIYI_OP_STATE_CHANGE        0x03
#define QIYI_OP_SYNC_CONFIRMATION   0x04
#define QIYI_OP_CURRENT_STATE       0x05

// Byte offsets into a decoded message
#define QIYI_OFFSET_STATE           7   // 27 bytes, 54 facelet colours
#define QIYI_OFFSET_MOVE            34  // state change only
#define QIYI_OFFSET_BATTERY         35
#define QIYI_OFFSET_NEEDS_ACK       91  // state change only

// Whether a message of the given length carries a byte at offset: the last
// two bytes are the CRC, not content
#define QIYI_HAS(length, offset)    ((offset) + 2 < (length))

// The cube says nothing at all until it has been greeted, so a lost hello
// would leave a connection that never reports a single move. Keep greeting it
// until it answers.
#define QIYI_HELLO_RETRY_MS         1000

// Company identifier under which some cubes advertise their MAC
#define QIYI_MANUFACTURER_ID        0x0504

// App hello, to be followed by the cube's own MAC. What these bytes mean is
// not known.
static const uint8_t QIYI_HELLO[] = {0x00, 0x6B, 0x01, 0x00, 0x00, 0x22, 0x06, 0x00, 0x02, 0x08, 0x00};

// Facelet colours: 0 orange (L), 1 red (R), 2 yellow (D), 3 white (U), 4 green (F), 5 blue (B)
static const char QIYI_FACES[] = "LRDUFB";
static const char QIYI_SOLVED[] = "UUUUUUUUURRRRRRRRRFFFFFFFFFDDDDDDDDDLLLLLLLLLBBBBBBBBB";

// Move codes 1 to 12 are L' L R' R D' D U' U F' F B' B: (code - 1) / 2 gives
// the face (here as its URFDLB index) and odd codes are counter-clockwise
static const uint8_t QIYI_MOVES[] = {4, 1, 3, 0, 2, 5};

// Names the cubes go by. A GAN Gen1 cube has the very same service and
// characteristic, so the name is what tells them apart.
static const char * QIYI_NAME_PREFIXES[] = {"QY-QYSC", "XMD-TornadoV4-i"};

// Names end with the last two bytes of the MAC. The first four depend on the
// model, which is how the MAC can be rebuilt when nothing else gives it away.
static const uint8_t QIYI_MAC_HEAD_A[] = {0xCC, 0xA2, 0x00, 0x00};          // QY-QYSC-A-XXXX
static const uint8_t QIYI_MAC_HEAD_S[] = {0xCC, 0xA3, 0x00, 0x00};          // QY-QYSC-S-XXXX
static const uint8_t QIYI_MAC_HEAD_TORNADO[] = {0xCC, 0xA6, 0x00, 0x00};    // XMD-TornadoV4-i-XXXX

static uint8_t _qiyi_mac[6];                    // the cube's MAC, most significant byte first
static volatile bool _qiyi_greeting = false;    // hello sent, no answer yet
static volatile uint32_t _qiyi_hello_ms = 0;    // when the last hello was sent
static SemaphoreHandle_t _qiyi_write_lock = nullptr;

// ----------------------------------------------------------------------------
// AES
// ----------------------------------------------------------------------------

// Same key for every cube, and no IV: every block is encrypted on its own
static const uint8_t QIYI_AES128_KEY[16] = { 0x57, 0xB1, 0xF9, 0xAB, 0xCD, 0x5A, 0xE8, 0xA7, 0x9C, 0xB9, 0x8C, 0xE7, 0x57, 0x8C, 0x51, 0x08 };
static const uint8_t QIYI_AES128_IV[16] = { 0 };

void qiyi_init_aes128() {
    aes128_init((uint8_t *) QIYI_AES128_KEY, (uint8_t *) QIYI_AES128_IV);
}

// ----------------------------------------------------------------------------
// Identification
// ----------------------------------------------------------------------------

static bool qiyi_is_qiyi_name(const char * name) {
    for (uint8_t i=0; i<sizeof(QIYI_NAME_PREFIXES) / sizeof(QIYI_NAME_PREFIXES[0]); i++) {
        if (strncmp(name, QIYI_NAME_PREFIXES[i], strlen(QIYI_NAME_PREFIXES[i])) == 0) return true;
    }
    return false;
}

// The name the device reports once connected and the one it advertises need
// not be the same: returns whichever is a QiYi name, or nullptr if neither is
static const char * qiyi_name() {
    if (qiyi_is_qiyi_name(bluetooth_peer_name())) return bluetooth_peer_name();
    if (qiyi_is_qiyi_name(bluetooth_peer_advertised_name())) return bluetooth_peer_advertised_name();
    return nullptr;
}

// ----------------------------------------------------------------------------
// MAC
// ----------------------------------------------------------------------------

static uint8_t qiyi_hex(char c) {
    if ('0' <= c && c <= '9') return c - '0';
    if ('a' <= c && c <= 'f') return c - 'a' + 10;
    if ('A' <= c && c <= 'F') return c - 'A' + 10;
    return 0xFF;
}

// Reads the last two MAC bytes from a QiYi cube name into tail and returns the
// first four for that model, or nullptr if this is not a QiYi cube name
static const uint8_t * qiyi_mac_from_name(const char * name, uint8_t * tail) {

    size_t len = strlen(name);
    if ((len < 5) || (name[len - 5] != '-')) return nullptr;
    for (uint8_t i=0; i<2; i++) {
        uint8_t high = qiyi_hex(name[len - 4 + 2*i]);
        uint8_t low = qiyi_hex(name[len - 3 + 2*i]);
        if ((high > 0x0F) || (low > 0x0F)) return nullptr;
        tail[i] = (high << 4) | low;
    }

    if ((len == 14) && (strncmp(name, "QY-QYSC-", 8) == 0)) {
        return ((name[8] == 'A') || (name[8] == 'a')) ? QIYI_MAC_HEAD_A : QIYI_MAC_HEAD_S;
    }
    if (strncmp(name, "XMD-TornadoV4-i", 15) == 0) {
        if ((len == 20) || ((len == 22) && (name[15] == '-'))) return QIYI_MAC_HEAD_TORNADO;
    }
    return nullptr;

}

// The cube only answers a hello that carries its own MAC. In order of trust:
// the advertisement's manufacturer data, the address we are connected to
// (unless its last bytes disagree with the name, which means it is a random
// address and not the MAC), and last a guess from the name.
static void qiyi_find_mac(const char * name, uint8_t * mac) {

    // Manufacturer data: company id, then the MAC least significant byte first
    uint8_t * mfr;
    uint8_t mfr_len = bluetooth_peer_manufacturer_data(&mfr);
    if ((mfr_len >= 8) && (mfr[0] == (QIYI_MANUFACTURER_ID & 0xFF)) && (mfr[1] == (QIYI_MANUFACTURER_ID >> 8))) {
        for (uint8_t i=0; i<6; i++) mac[i] = mfr[2 + 5 - i];
        #if DEBUG > 0
            Serial.printf("[QY ] MAC from advertisement: %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        #endif
        return;
    }

    uint8_t tail[2];
    const uint8_t * head = qiyi_mac_from_name(name, tail);
    unsigned char * addr = bluetooth_peer_addr();

    if ((head == nullptr) || ((addr[4] == tail[0]) && (addr[5] == tail[1]))) {
        memcpy(mac, addr, 6);
        #if DEBUG > 0
            Serial.printf("[QY ] MAC from address: %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        #endif
        return;
    }

    memcpy(mac, head, 4);
    mac[4] = tail[0];
    mac[5] = tail[1];
    #if DEBUG > 0
        Serial.printf("[QY ] MAC guessed from name: %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    #endif

}

// ----------------------------------------------------------------------------
// Incoming
// ----------------------------------------------------------------------------

// CRC-16/MODBUS
uint16_t qiyi_crc(uint8_t * data, uint8_t len) {
    uint16_t crc = 0xFFFF;
    for (uint8_t i=0; i<len; i++) {
        crc ^= data[i];
        for (uint8_t j=0; j<8; j++) {
            crc = (crc & 0x01) > 0 ? (crc >> 1) ^ 0xA001 : crc >> 1;
        }
    }
    return crc;
}

// Facelets are 4-bit colours, low nibble first, in the usual URFDLB facelet
// order. Any value that is not a colour means a corrupt message: better drop
// it than report a made-up state.
static bool qiyi_decode_state(uint8_t * data, char * facelet) {
    for (uint8_t i=0; i<54; i++) {
        uint8_t colour = (data[i >> 1] >> ((i & 1) << 2)) & 0x0F;
        if (colour > 5) return false;
        facelet[i] = QIYI_FACES[colour];
    }
    facelet[54] = 0;
    return true;
}

static void qiyi_report_state(char * facelet) {
    cube_solved(facelet);
    cube_state(facelet, 54);
}

static void qiyi_report_battery(uint8_t * data) {
    uint8_t battery = data[QIYI_OFFSET_BATTERY];
    cube_set_battery(battery > 100 ? 100 : battery);
}

void qiyi_data_callback(uint8_t* raw, uint16_t len) {

    // Whole blocks only, and on a copy
    len &= ~0x0F;
    if (len > QIYI_MESSAGE_MAX) len = QIYI_MESSAGE_MAX;
    if (len == 0) return;
    uint8_t data[QIYI_MESSAGE_MAX];
    memcpy(data, raw, len);

    #if DEBUG > 1
        Serial.printf("[QY ] Received: ");
        for (uint16_t i=0; i<len; i++) {
            Serial.printf("%02X", data[i]);
        }
        Serial.println();
    #endif

    aes128_ecb_decode(data, len);

    #if DEBUG > 1
        Serial.printf("[QY ] Decoded: ");
        for (uint16_t i=0; i<len; i++) {
            Serial.printf("%02X", data[i]);
        }
        Serial.println();
    #endif

    // Header, a length that fits in what arrived, and a matching CRC
    if (data[0] != QIYI_HEADER) return;
    uint8_t length = data[1];
    if ((length < 5) || (length > len)) return;
    uint16_t crc = qiyi_crc(data, length - 2);
    if ((data[length - 2] != (crc & 0xFF)) || (data[length - 1] != (crc >> 8))) return;

    // Anything valid proves the cube heard the hello
    _qiyi_greeting = false;

    char facelet[55];
    uint8_t opcode = data[2];

    if (opcode == QIYI_OP_CUBE_HELLO) {

        if (!QIYI_HAS(length, QIYI_OFFSET_BATTERY)) return;
        qiyi_data_send_ack(data);
        qiyi_report_battery(data);
        if (qiyi_decode_state(&data[QIYI_OFFSET_STATE], facelet)) qiyi_report_state(facelet);

    } else if (opcode == QIYI_OP_STATE_CHANGE) {

        if (!QIYI_HAS(length, QIYI_OFFSET_NEEDS_ACK)) return;

        // The cube asks for an ACK when it believes it got solved. Solving
        // during fast slice moves (an H-perm, say) can make it skip reporting
        // the solved state and raise the flag on a message whose state is not
        // solved, so the flag wins over the state bytes.
        bool needs_ack = (data[QIYI_OFFSET_NEEDS_ACK] == 1);
        if (needs_ack) qiyi_data_send_ack(data);
        qiyi_report_battery(data);

        uint8_t code = data[QIYI_OFFSET_MOVE];
        if ((1 <= code) && (code <= 12)) {
            cube_move(QIYI_MOVES[(code - 1) >> 1], (code & 1) ? 3 : 1);
        }

        if (needs_ack) {
            strcpy(facelet, QIYI_SOLVED);
            qiyi_report_state(facelet);
        } else if (qiyi_decode_state(&data[QIYI_OFFSET_STATE], facelet)) {
            qiyi_report_state(facelet);
        }

    } else if ((opcode == QIYI_OP_SYNC_CONFIRMATION) || (opcode == QIYI_OP_CURRENT_STATE)) {

        if (!QIYI_HAS(length, QIYI_OFFSET_BATTERY)) return;
        qiyi_report_battery(data);
        if (qiyi_decode_state(&data[QIYI_OFFSET_STATE], facelet)) qiyi_report_state(facelet);

    }

}

// ----------------------------------------------------------------------------
// Outgoing
// ----------------------------------------------------------------------------

void qiyi_data_send(uint8_t* data, uint8_t len) {

    uint8_t length = len + 4;
    uint8_t msglen = (length + 15) & ~0x0F;
    if (msglen > QIYI_MESSAGE_MAX) return;

    uint8_t msg[QIYI_MESSAGE_MAX] = {0};
    msg[0] = QIYI_HEADER;
    msg[1] = length;
    memcpy(&msg[2], data, len);
    uint16_t crc = qiyi_crc(msg, length - 2);
    msg[length - 2] = (crc & 0xFF);
    msg[length - 1] = (crc >> 8);

    #if DEBUG > 1
        Serial.printf("[QY ] Sending: ");
        for (uint16_t i=0; i<msglen; i++) {
            Serial.printf("%02X", msg[i]);
        }
        Serial.println();
    #endif

    aes128_ecb_encode(msg, msglen);
    qiyi_data_send_raw(msg, msglen);

}

// An ACK echoes the opcode and timestamp of the message it acknowledges
void qiyi_data_send_ack(uint8_t * data) {
    uint8_t ack[5];
    memcpy(ack, &data[2], 5);
    qiyi_data_send(ack, sizeof(ack));
}

void qiyi_data_send_hello() {

    uint8_t data[sizeof(QIYI_HELLO) + 6];
    memcpy(data, QIYI_HELLO, sizeof(QIYI_HELLO));

    // The cube's MAC, least significant byte first
    for (uint8_t i=0; i<6; i++) {
        data[sizeof(QIYI_HELLO) + i] = _qiyi_mac[5 - i];
    }

    _qiyi_hello_ms = millis();
    qiyi_data_send(data, sizeof(data));

}

// Sync state: the cube takes the given state, here the solved one, as its
// own, and answers with a sync confirmation carrying it. What the four bytes
// after the opcode and the two after the state mean is not known.
void qiyi_reset() {
    uint8_t data[34] = {
        0x04, 0x17, 0x88, 0x8b, 0x31, 0x33,
        0x33, 0x33, 0x33, 0x13, 0x11, 0x11,
        0x11, 0x11, 0x44, 0x44, 0x44, 0x44,
        0x24, 0x22, 0x22, 0x22, 0x22, 0x00,
        0x00, 0x00, 0x00, 0x50, 0x55, 0x55,
        0x55, 0x55, 0x00, 0x00};
    qiyi_data_send(data, sizeof(data));
}

// ----------------------------------------------------------------------------
// Bluetooth
// ----------------------------------------------------------------------------

// A single characteristic for both writes and notifications
const uint8_t QIYI_UUID_SERVICE_DATA[] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xF0, 0xFF, 0x00, 0x00 };
const uint8_t QIYI_UUID_CHARACTERISTIC_DATA[] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xF6, 0xFF, 0x00, 0x00 };

BLEClientService _qiyi_service_data(QIYI_UUID_SERVICE_DATA);
BLEClientCharacteristic _qiyi_characteristic_data(QIYI_UUID_CHARACTERISTIC_DATA);

void qiyi_data_send_raw(uint8_t* data, uint16_t len) {

    // Hellos are sent from the main loop and ACKs from the notification
    // callback, which runs on another task, and only one acknowledged write
    // can be in flight on a connection: they take turns
    xSemaphoreTake(_qiyi_write_lock, portMAX_DELAY);

    // Bluefruit's write() always sends a Write Command, which a characteristic
    // that does not declare write-without-response drops silently, so use an
    // acknowledged write whenever it is offered
    uint16_t sent;
    if (_qiyi_characteristic_data.properties() & CHR_PROPS_WRITE) {
        sent = _qiyi_characteristic_data.write_resp(data, len);
    } else {
        sent = _qiyi_characteristic_data.write(data, len);
    }

    xSemaphoreGive(_qiyi_write_lock);

    #if DEBUG > 1
        Serial.printf("[QY ] Written %d of %d bytes\n", sent, len);
    #endif
    (void) sent;

}

bool qiyi_start(uint16_t conn_handle) {

    (void) conn_handle;

    // A greeting left over from a previous connection must not go on writing
    // to whatever this new device turns out to be
    _qiyi_greeting = false;

    // Discover services & characteristics
    if (!bluetooth_discover_service(&_qiyi_service_data, "QY ", "data")) return false;
    if (!bluetooth_discover_characteristic(&_qiyi_characteristic_data, "QY ", "data")) return false;

    // A GAN Gen1 cube has this same service and characteristic
    const char * name = qiyi_name();
    if (!name) {
        #if DEBUG > 0
            Serial.printf("[QY ] '%s' is not a QiYi cube name. Skipping.\n", bluetooth_peer_name());
        #endif
        return false;
    }

    // The hello is a 32-byte write and a state change a 96-byte notification.
    // Neither fits the default 23-byte ATT MTU: a notification cannot be
    // longer than the MTU allows, and Bluefruit would split the write into
    // pieces that each reach the cube as a separate message.
    uint16_t mtu = bluetooth_request_mtu(QIYI_MESSAGE_MAX + 3);
    if (mtu < QIYI_MESSAGE_MAX + 3) {
        #if DEBUG > 0
            Serial.printf("[QY ] ATT MTU %d is too small, the cube will not get through\n", mtu);
        #endif
    }

    // Enable notifications
    if (!_qiyi_characteristic_data.enableNotify()) {
        #if DEBUG > 0
            Serial.println("[QY ] Error enabling notifications");
        #endif
    }

    // Set up encryption
    qiyi_init_aes128();

    // Greet the cube, and keep doing it from qiyi_loop until it answers
    qiyi_find_mac(name, _qiyi_mac);
    qiyi_data_send_hello();
    _qiyi_greeting = true;

    // Set cube as 3x3x3
    g_puzzle = PUZZLE_3x3x3;

    // Register callbacks: the battery level comes with every message from
    // the cube, so there is nothing to ask for
    cube_set_cube_callbacks(nullptr, qiyi_reset);

    return true;

}

void qiyi_loop() {

    if (!_qiyi_greeting) return;

    // Disconnected meanwhile
    if (!_qiyi_characteristic_data.discovered()) {
        _qiyi_greeting = false;
        return;
    }

    if (millis() - _qiyi_hello_ms < QIYI_HELLO_RETRY_MS) return;

    #if DEBUG > 0
        Serial.println("[QY ] No answer from the cube yet, greeting it again");
    #endif
    qiyi_data_send_hello();

}

void qiyi_init() {

    _qiyi_write_lock = xSemaphoreCreateMutex();

    // Notifications
    _qiyi_characteristic_data.setNotifyCallback([](BLEClientCharacteristic* chr, uint8_t* data, uint16_t len) {
        qiyi_data_callback(data, len);
    });

    // Init objects
    if (!_qiyi_service_data.begin()) {
        #if DEBUG > 1
            Serial.println("[QY ] Error initializing data service");
        #endif
    }
    _qiyi_characteristic_data.begin();

}
