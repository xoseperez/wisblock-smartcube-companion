#include <Arduino.h>
#include <AES.h>
#include <bluefruit.h>

#include "config.h"
#include "bluetooth.h"
#include "utils.h"
#include "cube.h"
#include "qiyi.h"
#include "crypto.h"

static const char QIYI_FACES[] = "LRDUFB";
static const uint8_t QIYI_MOVES[] = {4, 1, 3, 0, 2, 5};

extern uint8_t g_puzzle;

// ----------------------------------------------------------------------------
// AES
// ----------------------------------------------------------------------------

static const uint8_t QIYI_AES128_KEY[]  = {  87, 177, 249, 171, 205, 90, 232, 167, 156, 185, 140, 231, 87, 140, 81, 8 };
static const uint8_t QIYI_AES128_IV[16]   = { 0 };

void qiyi_init_aes128() {
    aes128_init((uint8_t *) QIYI_AES128_KEY, (uint8_t *) QIYI_AES128_IV);
}

// ----------------------------------------------------------------------------
// 
// ----------------------------------------------------------------------------

uint16_t qiyi_crc(uint8_t * data, uint8_t len) {
    uint16_t crc = 0xFFFF;
    for (uint8_t i=0; i<len; i++) {
        crc ^= data[i];
        for (uint8_t j=0; j<8; j++) {
            crc = (crc & 0x01) > 0 ? (crc >> 1) ^ 0xa001 : crc >> 1;
        }
    }
    return crc;
}

void qiyi_parse_state(uint8_t* data) {

    char facelet[55] = {0};    
    for (uint8_t i=0; i<54; i++) {
        facelet[i] = QIYI_FACES[data[i>>1] >> (i % 2 << 2) & 0x0F];
    }

    // Solved
    cube_solved(facelet);

    // State
    cube_state(facelet, 54);

}

void qiyi_data_callback(uint8_t* data, uint16_t len) {

    #if DEBUG > 1
        Serial.printf("[QY ] Received: ");
        for (uint16_t i=0; i<len; i++) {
            Serial.printf("%02X", data[i]);
        }
        Serial.println();
    #endif

    if (aes128_decode(data, len)) {

        #if DEBUG > 1
            Serial.printf("[QY ] Decoded: ");
            for (uint16_t i=0; i<len; i++) {
                Serial.printf("%02X", data[i]);
            }
            Serial.println();
        #endif

        // Check header
        if (data[0] != 0xFE) return;

        // CRC check
        uint16_t crc = qiyi_crc(data, len-2);
        if (data[len-2] != (crc & 0xFF)) return;
        if (data[len-1] != (crc >> 8)) return;
        
        // Get opcode
        uint8_t opcode = data[1];

        // Get timestamp
        uint32_t timestamp = (data[2] << 24) + (data[3] << 16) + (data[4] << 8) + (data[2] << 0);
        timestamp /= 1.6;

        // Cube hello
        if (opcode == 0x02) {

            qiyi_data_send_ack(data);
            qiyi_parse_state(&data[7]);
            cube_set_battery(data[35]);

        // State change
        } else if (opcode == 0x03) {

            if (data[91] == 1) qiyi_data_send_ack(data);

            uint8_t move = data[34] - 1;
            cube_move(QIYI_MOVES[move >> 1], move % 1 ? 1 : 3);
            qiyi_parse_state(&data[7]);
            cube_set_battery(data[35]);

        // Sync confirmation
        } else if (opcode == 0x04) {

            qiyi_parse_state(&data[7]);
            cube_set_battery(data[35]);

        }

    }

}

void qiyi_data_send(uint8_t* data, uint16_t len) {

    // Get length of the packet (multiples of 16)
    uint16_t msglen = 16 * ceil((len + 4) / 16.0);
    uint8_t msg[msglen] = {0};
    
    // Magic byte
    msg[0] = 0xfe;
    
    // Total length of the payload
    msg[1] = len + 4;
    
    // Copy message
    memcpy(&msg[2], data, len);
    
    // Add CRC
    uint16_t crc = qiyi_crc(msg, len+2);
    msg[2+len+0] = (crc & 0xFF);
    msg[2+len+1] = (crc >> 8);

    #if DEBUG > 1
        Serial.printf("[QY ] Sending: 0x");
        for (uint16_t i=0; i<msglen; i++) {
            Serial.printf("%02X", msg[i]);
        }
        Serial.println();
    #endif

    // Encode
    aes128_encode(msg, msglen);

    #if DEBUG > 1
        Serial.printf("[QY ] Encrypted: 0x");
        for (uint16_t i=0; i<msglen; i++) {
            Serial.printf("%02X", msg[i]);
        }
        Serial.println();
    #endif

    // Send
    qiyi_data_send_raw(msg, msglen);

}

void qiyi_data_send_ack(uint8_t * data) {
    uint8_t ack[5];
    memcpy(ack, &data[2], 5);
    qiyi_data_send(ack, sizeof(ack));
}

void qiyi_data_send_hello() {

    uint8_t data[QIYI_HELLO_LEN+6];

    // Copy message
    uint8_t content[] = QIYI_HELLO_DATA;
    memcpy(data, content, QIYI_HELLO_LEN);

    // Copy MAC reversed
    unsigned char * mac = bluetooth_peer_addr();
    for (uint8_t i=0; i<6; i++) {
        data[QIYI_HELLO_LEN+i] = mac[5-i];
    }

    qiyi_data_send(data, sizeof(data));

}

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

void qiyi_battery() {
}

// ----------------------------------------------------------------------------
// Bluetooth
// ----------------------------------------------------------------------------

const uint8_t QIYI_UUID_SERVICE_DATA[] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xF0, 0xFF, 0x00, 0x00 };
const uint8_t QIYI_UUID_CHARACTERISTIC_DATA[] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xF6, 0xFF, 0x00, 0x00 };

BLEClientService _qiyi_service_data(QIYI_UUID_SERVICE_DATA);
BLEClientCharacteristic _qiyi_characteristic_data(QIYI_UUID_CHARACTERISTIC_DATA);

void qiyi_data_send_raw(uint8_t* data, uint16_t len) {
    uint16_t response = _qiyi_characteristic_data.write(data, len);
    #if DEBUG > 1
        Serial.printf("[QY ] Data write response: %d\n", response);
    #endif
}

bool qiyi_start(uint16_t conn_handle) {

    // Discover services & characteristics
    if (!bluetooth_discover_service(&_qiyi_service_data, "QY ", "data")) return false;
    if (!bluetooth_discover_characteristic(&_qiyi_characteristic_data, "QY ", "data")) return false;
    
    // Enable notifications
    if (!_qiyi_characteristic_data.enableNotify()) {
        #if DEBUG > 1
            Serial.println("[QY ] Error enabling notifications");
        #endif
    }

    // Set up encryption
    qiyi_init_aes128();

    // Send hello message to the cube
    qiyi_data_send_hello();
    
    // Set cube as 3x3x3
    g_puzzle = PUZZLE_3x3x3;

    // Register callbacks
    cube_set_cube_callbacks(qiyi_battery, qiyi_reset);

    return true;
    
}

void qiyi_init() {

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