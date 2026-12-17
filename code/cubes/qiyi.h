#ifndef _QIYI_H
#define _QIYI_H

#define QIYI_HELLO_DATA {0x00, 0x6b, 0x01, 0x00, 0x00, 0x22, 0x06, 0x00, 0x02, 0x08, 0x00}
#define QIYI_HELLO_LEN 11

void qiyi_init();
bool qiyi_start(uint16_t conn_handle);

// privates
void qiyi_data_send_raw(uint8_t* data, uint16_t len);
void qiyi_data_send_ack(uint8_t * data);
void qiyi_data_send(uint8_t* data, uint16_t len);

#endif // _QIYI_H