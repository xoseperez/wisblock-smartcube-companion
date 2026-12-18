#ifndef _QIYI_H
#define _QIYI_H

void qiyi_init();
bool qiyi_start(uint16_t conn_handle);
void qiyi_loop();

// privates
void qiyi_data_send_raw(uint8_t* data, uint16_t len);
void qiyi_data_send_ack(uint8_t * data);
void qiyi_data_send(uint8_t* data, uint8_t len);

#endif // _QIYI_H
