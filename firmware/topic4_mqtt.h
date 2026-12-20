#ifndef TOPIC4_MQTT_H
#define TOPIC4_MQTT_H

#include <stdint.h>
#include "topic4_vibration.h"

int topic4_mqtt_init_and_connect(void);
int topic4_mqtt_is_connected(void);
int topic4_mqtt_reconnect(void);
int topic4_mqtt_publish_features(const topic4_feature_t *feat);
int topic4_mqtt_publish_wave_chunk(uint32_t frame_id,
                                   uint32_t chunk_idx,
                                   uint32_t chunk_total,
                                   const int16_t *samples,
                                   uint32_t sample_cnt);
int topic4_mqtt_publish_raw_payload(const char *payload, int payload_len);
void topic4_mqtt_yield(void);

uint32_t topic4_mqtt_get_disconnect_count(void);
uint32_t topic4_mqtt_get_pub_ok_count(void);
uint32_t topic4_mqtt_get_pub_fail_count(void);
uint32_t topic4_mqtt_get_chunk_ok_count(void);
uint32_t topic4_mqtt_get_chunk_fail_count(void);

#endif /* TOPIC4_MQTT_H */
