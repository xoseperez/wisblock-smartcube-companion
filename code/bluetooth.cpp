#include <Arduino.h>
#include <bluefruit.h>

#include "config.h"
#include "bluetooth.h"
#include "utils.h"
#include "cube.h"
#include "timer.h"
#include "system.h"

#define MACS_MAX 20
unsigned char mac_values[MACS_MAX][6];
unsigned long mac_time[MACS_MAX] = {0};
unsigned short mac_count = 0;

uint16_t _bluetooth_handle = 0;
unsigned char _bluetooth_local_addr[6]; // MAC of the current device
char _bluetooth_peer_name[32]; // Name of the cube we are connected to 
unsigned char _bluetooth_peer_addr[6]; // MAC of the cube we are connected to

// Name and manufacturer specific data in the advertisement we last connected
// from, and the address it came from (some cubes only reveal their MAC in there)
unsigned char _bluetooth_adv_addr[6];
char _bluetooth_adv_name[32];
uint8_t _bluetooth_adv_mfr_data[31];
uint8_t _bluetooth_adv_mfr_len = 0;

// ----------------------------------------------------------------------------
// Bluetooth utils
// ----------------------------------------------------------------------------

unsigned char * bluetooth_local_addr() {
    return _bluetooth_local_addr;
}

unsigned char * bluetooth_peer_addr() {
    return _bluetooth_peer_addr;
}

char * bluetooth_peer_name() {
    return _bluetooth_peer_name;
}

// Name advertised by the device we are connected to, which is not always the
// one the device reports once connected (bluetooth_peer_name). Empty if none.
char * bluetooth_peer_advertised_name() {
    static char none[1] = {0};
    if (memcmp(_bluetooth_adv_addr, _bluetooth_peer_addr, 6) != 0) return none;
    return _bluetooth_adv_name;
}

// Manufacturer specific data (company id first, little endian) advertised by
// the device we are connected to. Returns its length, 0 if there was none.
uint8_t bluetooth_peer_manufacturer_data(uint8_t ** data) {
    if (memcmp(_bluetooth_adv_addr, _bluetooth_peer_addr, 6) != 0) return 0;
    *data = _bluetooth_adv_mfr_data;
    return _bluetooth_adv_mfr_len;
}

// Bluefruit never starts an ATT MTU exchange as central, so the link stays at
// the default 23 bytes (20 of payload) unless asked. The answer is handled by
// the BLE task, so this waits for it here. Returns the MTU in use afterwards.
uint16_t bluetooth_request_mtu(uint16_t mtu) {

    BLEConnection * connection = Bluefruit.Connection(_bluetooth_handle);
    if (!connection) return 0;

    uint16_t max = Bluefruit.getMaxMtu(BLE_GAP_ROLE_CENTRAL);
    if (mtu > max) mtu = max;

    uint16_t current = connection->getMtu();
    if (current >= mtu) return current;

    if (connection->requestMtuExchange(mtu)) {
        uint32_t start = millis();
        while (millis() - start < BLE_MTU_TIMEOUT) {
            // Fetch it again every time: it is gone if the peer disconnects meanwhile
            connection = Bluefruit.Connection(_bluetooth_handle);
            if (!connection) return 0;
            if (connection->getMtu() != current) break;
            delay(10);
        }
    }

    #if DEBUG > 0
        Serial.printf("[BLE] ATT MTU: %d\n", connection->getMtu());
    #endif

    return connection->getMtu();

}

bool bluetooth_connected() {
    return Bluefruit.Central.connected(_bluetooth_handle);
}

bool bluetooth_discover_service(BLEClientService * service, const char * header, const char * name) {
    if ( !service->discover(_bluetooth_handle) ) {
        #if DEBUG > 0
            Serial.printf("[%s] Service '%s' not found. Skipping.\n", header, name);
        #endif
        return false;
    }
    #if DEBUG > 0
        Serial.printf("[%s] Service '%s' found.\n", header, name);
    #endif
    return true;
}

bool bluetooth_discover_characteristic(BLEClientCharacteristic * characteristic, const char * header, const char * name) {
    if (!characteristic->discover()) {
        #if DEBUG > 0
            Serial.printf("[%s] Characteristic '%s' not found. Skipping.\n", header, name);
        #endif
        return false;
    }
    #if DEBUG > 0
        Serial.printf("[%s] Characteristic '%s' found.\n", header, name);
    #endif
    return true;
}

// ----------------------------------------------------------------------------
// Bluetooth callbacks
// ----------------------------------------------------------------------------

void bluetooth_scan_callback(ble_gap_evt_adv_report_t* report) {

    // Get device MAC
    char mac[6];
    for (unsigned char i=0; i<6; i++) {
        mac[i] = report->peer_addr.addr[5-i];
    }
    
    // Check if we have already seen it in the last BLE_TIMEOUT ms
    bool found = false;
    unsigned char slot = 0;
    unsigned char free_slot = MACS_MAX;
    for (slot=0; slot<MACS_MAX; slot++) {
        if ((0 == mac_time[slot]) || (millis() - mac_time[slot] > BLE_TIMEOUT)) {
            if (free_slot == MACS_MAX) free_slot = slot;
            continue;
        }
        if (memcmp(mac_values[slot], mac, 6) == 0) {
            found = true;
            mac_time[slot] = millis();
            break;
        }
    }

    // If not found add it and report it
    if ((!found) && (free_slot < MACS_MAX)) {

        // Add it to the list
        memcpy(mac_values[free_slot], mac, 6);
        mac_time[free_slot] = millis();

        // Keep the name and manufacturer data of the device we are about to connect to
        memcpy(_bluetooth_adv_addr, mac, 6);
        memset(_bluetooth_adv_name, 0, sizeof(_bluetooth_adv_name));
        bool complete = Bluefruit.Scanner.parseReportByType(report, BLE_GAP_AD_TYPE_COMPLETE_LOCAL_NAME, (uint8_t*) _bluetooth_adv_name, sizeof(_bluetooth_adv_name) - 1);
        if (!complete) {
            Bluefruit.Scanner.parseReportByType(report, BLE_GAP_AD_TYPE_SHORT_LOCAL_NAME, (uint8_t*) _bluetooth_adv_name, sizeof(_bluetooth_adv_name) - 1);
        }
        _bluetooth_adv_mfr_len = Bluefruit.Scanner.parseReportByType(report, BLE_GAP_AD_TYPE_MANUFACTURER_SPECIFIC_DATA, _bluetooth_adv_mfr_data, sizeof(_bluetooth_adv_mfr_data));

        #if DEBUG > 0

            Serial.printf("[BLE] Packet from ");
            
            // MAC is in little endian --> print reverse
            Serial.printBufferReverse(report->peer_addr.addr, 6, ':');

            // RSSI
            Serial.printf(", RSSI: %d dBm", report->rssi);

            // Device name
            if (complete) {
                Serial.printf(", complete name: %s\n", _bluetooth_adv_name);
            } else if (_bluetooth_adv_name[0]) {
                Serial.printf(", short name   : %s\n", _bluetooth_adv_name);
            } else {
                Serial.printf("\n");
            }
        
        #endif

        // Connect to device
        Bluefruit.Central.connect(report);

    }
   

}

void bluetooth_connect_callback(uint16_t conn_handle) {
    
    _bluetooth_handle = conn_handle;
    BLEConnection* connection = Bluefruit.Connection(conn_handle);

    // Check if sleeping
    if (system_sleeping()) {
        connection->disconnect();
        return;
    }

    // Get the reference to current connection
    ble_gap_addr_t ble_addr = connection->getPeerAddr();
    _bluetooth_peer_addr[0] = ble_addr.addr[5];
    _bluetooth_peer_addr[1] = ble_addr.addr[4];
    _bluetooth_peer_addr[2] = ble_addr.addr[3];
    _bluetooth_peer_addr[3] = ble_addr.addr[2];
    _bluetooth_peer_addr[4] = ble_addr.addr[1];
    _bluetooth_peer_addr[5] = ble_addr.addr[0];

    // Name as the device reports it, or as advertised if it does not answer.
    // The read does not terminate the string, so leave room for that.
    memset(_bluetooth_peer_name, 0, sizeof(_bluetooth_peer_name));
    connection->getPeerName(_bluetooth_peer_name, sizeof(_bluetooth_peer_name) - 1);
    if (0 == _bluetooth_peer_name[0]) {
        strcpy(_bluetooth_peer_name, bluetooth_peer_advertised_name());
    }
    
    #if DEBUG > 0
        Serial.printf("[BLE] Connected to %02X:%02X:%02X:%02X:%02X:%02X (%s)\n", 
            _bluetooth_peer_addr[0],_bluetooth_peer_addr[1],_bluetooth_peer_addr[2],
            _bluetooth_peer_addr[3],_bluetooth_peer_addr[4],_bluetooth_peer_addr[5],
            _bluetooth_peer_name
        );
    #endif

    // Check if device is a supported cube
    if (cube_bind(conn_handle)) {
        bluetooth_scan(false);
    } else if (timer_bind(conn_handle)) {
        bluetooth_scan(false);
    } else {
        connection->disconnect();
    }

}

void bluetooth_disconnect_callback(uint16_t conn_handle, uint8_t reason) {
  
    (void) conn_handle;
    (void) reason;
  
    #if DEBUG > 0
        // BLE_HCI_LOCAL_HOST_TERMINATED_CONNECTION (0x16) is a normal termination 
        Serial.printf("[BLE] Disconnected, reason 0x%02X\n", reason);
    #endif

    cube_unbind();
    bluetooth_scan(!system_sleeping());

}

// ----------------------------------------------------------------------------
// Main bluetooth methods
// ----------------------------------------------------------------------------

void bluetooth_scan(bool scan) {

    if (scan) {
        
        /* Start Central Scanning
        * - Enable auto scan if disconnected
        * - Filter out packet with a min rssi
        * - Interval = 100 ms, window = 50 ms
        * - Use active scan (used to retrieve the optional scan response adv packet)
        * - Start(0) = will scan forever since no timeout is given
        */
        Bluefruit.Scanner.setRxCallback(bluetooth_scan_callback);
        Bluefruit.Scanner.restartOnDisconnect(false);
        Bluefruit.Scanner.filterRssi(BLE_RSSI_FILTER);
        Bluefruit.Scanner.setInterval(160, 80);       // in units of 0.625 ms
        Bluefruit.Scanner.useActiveScan(true);        // Request scan response data
        Bluefruit.Scanner.start(0);                   // 0 = Don't stop scanning after n seconds

        #if DEBUG > 0
            Serial.println("[BLE] Start scanning");
        #endif

    } else {
        
        Bluefruit.Scanner.stop();

        #if DEBUG > 0
            Serial.println("[BLE] Stop scanning");
        #endif

    }
    
}

void bluetooth_disconnect() {
    if (Bluefruit.Central.connected(_bluetooth_handle)) {
        BLEConnection* conn = Bluefruit.Connection(_bluetooth_handle);
        conn->disconnect();
    }
}

void bluetooth_setup() {

    // Initialize Bluefruit with maximum connections as Peripheral = 0, Central = 1
    // SRAM usage required by SoftDevice will increase dramatically with number of connections
    Bluefruit.setTxPower(BLE_TX_POWER);
    Bluefruit.configCentralBandwidth(BANDWIDTH_HIGH);  
    Bluefruit.begin(0, 1);

    // Get BLE address
    uint32_t addr_high = ((MAC_ADDRESS_HIGH) & 0x0000ffff) | 0x0000c000;
    uint32_t addr_low  = MAC_ADDRESS_LOW;
    _bluetooth_local_addr[0] = (addr_high >>  8) & 0xFF;
    _bluetooth_local_addr[1] = (addr_high >>  0) & 0xFF;
    _bluetooth_local_addr[2] = (addr_low  >> 24) & 0xFF;
    _bluetooth_local_addr[3] = (addr_low  >> 16) & 0xFF;
    _bluetooth_local_addr[4] = (addr_low  >>  8) & 0xFF;
    _bluetooth_local_addr[5] = (addr_low  >>  0) & 0xFF;
    #if DEBUG > 0
        Serial.printf("[BLE] Device addr: %02X:%02X:%02X:%02X:%02X:%02X\n", 
            _bluetooth_local_addr[0], _bluetooth_local_addr[1], _bluetooth_local_addr[2],
            _bluetooth_local_addr[3], _bluetooth_local_addr[4], _bluetooth_local_addr[5]
        );
    #endif

    // Set the BLE device name
    Bluefruit.setName(APP_NAME);

    // Callbacks for Central
    Bluefruit.Central.setConnectCallback(bluetooth_connect_callback);
    Bluefruit.Central.setDisconnectCallback(bluetooth_disconnect_callback);

    // Set the LED interval for blinky pattern on BLUE LED
    Bluefruit.setConnLedInterval(250);

}

void bluetooth_loop() {
}
