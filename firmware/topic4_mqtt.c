#include "topic4_mqtt.h"
#include "topic4_config.h"

#include <stdio.h>
#include <string.h>

#define IOT_LITEOS_ADAPT
#include "MQTTClient.h"
#include "iotda_root_ca.h"
#include "gpio_iotda_local.h"
#include "los_memory.h"

static MQTTClient g_mqtt_client = NULL;
static volatile int g_mqtt_connected = 0;
static volatile uint32_t g_disconnect_count = 0;
static volatile uint32_t g_pub_ok_count = 0;
static volatile uint32_t g_pub_fail_count = 0;
static volatile uint32_t g_chunk_ok_count = 0;
static volatile uint32_t g_chunk_fail_count = 0;
static int g_mqtt_global_inited = 0;

/* 优化 4：唯一复用的静态发送缓冲区（特征上报与波形分片上报共用，零动态分配） */
static char g_shared_tx_buf[TOPIC4_SHARED_TX_BUF_SIZE];

/* 路由表：优先实验室验证过的 IoTDA IP，失败后回退域名解析 */
static const char *g_route_target = "117.78.5.125";

const char *paho_lab_route(const char *host, int port);
const char *paho_lab_route(const char *host, int port)
{
    if (g_route_target != NULL && port == CONFIG_IOTDA_PORT && strcmp(host, CONFIG_IOTDA_HOST) == 0) {
        printf("[T4][MQTT] TCP route -> %s\r\n", g_route_target);
        return g_route_target;
    }
    return host;
}

static void conn_lost_cb(void *context, char *cause)
{
    (void)context;
    g_mqtt_connected = 0;
    g_disconnect_count++;
    printf("[T4][MQTT] connection_lost count=%u cause=%s\r\n",
           (unsigned)g_disconnect_count, (cause == NULL) ? "heartbeat_or_socket" : cause);
}

static int msg_arrived_cb(void *context, char *topic_name, int topic_len, MQTTClient_message *message)
{
    (void)context;
    (void)topic_len;
    if (message != NULL) {
        MQTTClient_freeMessage(&message);
    }
    if (topic_name != NULL) {
        MQTTClient_free(topic_name);
    }
    return 1;
}

static void delivered_cb(void *context, MQTTClient_deliveryToken dt)
{
    (void)context;
    (void)dt;
}

static int mqtt_connect_once(void)
{
    char broker_uri[160];
    const cert_string root_ca = {iotda_ca, sizeof(iotda_ca)};
    MQTTClient_SSLOptions tls = MQTTClient_SSLOptions_initializer;
    MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;

    if (!g_mqtt_global_inited) {
        MQTTClient_init_options init_opts = MQTTClient_init_options_initializer;
        MQTTClient_global_init(&init_opts);
        g_mqtt_global_inited = 1;
    }

    if (g_mqtt_client != NULL) {
        MQTTClient_destroy(&g_mqtt_client);
        g_mqtt_client = NULL;
    }

    tls.los_trustStore = &root_ca;
    tls.enableServerCertAuth = 1;
    tls.verify = 1;
    tls.sslVersion = MQTT_SSL_VERSION_TLS_1_2;
    tls.enabledCipherSuites = "ECDHE-RSA-AES128-GCM-SHA256";

    (void)snprintf(broker_uri, sizeof(broker_uri), "ssl://%s:%d", CONFIG_IOTDA_HOST, CONFIG_IOTDA_PORT);

    int rc = MQTTClient_create(&g_mqtt_client, broker_uri, CONFIG_CLIENT_ID,
                               MQTTCLIENT_PERSISTENCE_NONE, NULL);
    if (rc != MQTTCLIENT_SUCCESS) {
        printf("[T4][MQTT] create fail rc=%d\r\n", rc);
        return rc;
    }

    rc = MQTTClient_setCallbacks(g_mqtt_client, NULL, conn_lost_cb, msg_arrived_cb, delivered_cb);
    if (rc != MQTTCLIENT_SUCCESS) {
        printf("[T4][MQTT] setCallbacks fail rc=%d\r\n", rc);
        MQTTClient_destroy(&g_mqtt_client);
        g_mqtt_client = NULL;
        return rc;
    }

    conn_opts.keepAliveInterval = TOPIC4_MQTT_KEEPALIVE_S;
    conn_opts.connectTimeout = 10;
    conn_opts.cleansession = 1;
    conn_opts.ssl = &tls;
    conn_opts.username = CONFIG_DEVICE_ID;
    conn_opts.password = CONFIG_PASSWORD;

    printf("[T4][MQTT] connecting uri=%s ...\r\n", broker_uri);
    rc = MQTTClient_connect(g_mqtt_client, &conn_opts);
    if (rc != MQTTCLIENT_SUCCESS) {
        printf("[T4][MQTT] connect fail rc=%d\r\n", rc);
        MQTTClient_destroy(&g_mqtt_client);
        g_mqtt_client = NULL;
        return rc;
    }

    g_mqtt_connected = 1;
    printf("[T4][MQTT] connect success host=%s keepalive=%ds\r\n",
           CONFIG_IOTDA_HOST, TOPIC4_MQTT_KEEPALIVE_S);
    return MQTTCLIENT_SUCCESS;
}

int topic4_mqtt_init_and_connect(void)
{
    if (!CONFIG_IOTDA_HOST[0]) {
        printf("[T4][MQTT] IoTDA config missing\r\n");
        return -1;
    }

    g_route_target = "117.78.5.125";
    if (mqtt_connect_once() == MQTTCLIENT_SUCCESS) {
        return 0;
    }

    g_route_target = NULL; /* 回退真实 DNS */
    if (mqtt_connect_once() == MQTTCLIENT_SUCCESS) {
        return 0;
    }

    return -1;
}

int topic4_mqtt_is_connected(void)
{
    if (g_mqtt_client == NULL) {
        return 0;
    }
    int ok = MQTTClient_isConnected(g_mqtt_client);
    if (!ok && g_mqtt_connected) {
        g_mqtt_connected = 0;
        g_disconnect_count++;
        printf("[T4][MQTT] detected_disconnect count=%u\r\n", (unsigned)g_disconnect_count);
    }
    return ok ? 1 : 0;
}

int topic4_mqtt_reconnect(void)
{
    return (mqtt_connect_once() == MQTTCLIENT_SUCCESS) ? 0 : -1;
}

int topic4_mqtt_publish_raw_payload(const char *payload, int payload_len)
{
    if (!topic4_mqtt_is_connected()) {
        g_pub_fail_count++;
        return -1;
    }

    MQTTClient_message msg = MQTTClient_message_initializer;
    MQTTClient_deliveryToken token = 0;
    msg.qos = 0;
    msg.retained = 0;
    msg.payload = (void *)payload;
    msg.payloadlen = payload_len;

    int rc = MQTTClient_publishMessage(g_mqtt_client, TOPIC4_PUB_TOPIC, &msg, &token);
    if (rc == MQTTCLIENT_SUCCESS) {
        g_pub_ok_count++;
        return 0;
    }
    g_pub_fail_count++;
    printf("[T4][MQTT] publish fail rc=%d fail_total=%u\r\n", rc, (unsigned)g_pub_fail_count);
    return rc;
}

int topic4_mqtt_publish_features(const topic4_feature_t *feat)
{
    char s_mean[20], s_rms[20], s_p2p[20], s_freq[20], s_amp[20], s_hf[20];

    topic4_fmt_fixed2(feat->mean, s_mean, sizeof(s_mean));
    topic4_fmt_fixed2(feat->rms, s_rms, sizeof(s_rms));
    topic4_fmt_fixed2(feat->peak_to_peak, s_p2p, sizeof(s_p2p));
    topic4_fmt_fixed2(feat->dom_freq, s_freq, sizeof(s_freq));
    topic4_fmt_fixed2(feat->dom_amp, s_amp, sizeof(s_amp));
    topic4_fmt_fixed2(feat->hf_energy, s_hf, sizeof(s_hf));

    int len = snprintf(g_shared_tx_buf, sizeof(g_shared_tx_buf),
        "{\"services\":[{\"service_id\":\"%s\",\"properties\":{"
        "\"mean\":%s,\"rms\":%s,\"peak_to_peak\":%s,"
        "\"dom_freq\":%s,\"dom_amp\":%s,\"hf_energy\":%s,"
        "\"alarm\":%d,\"sample_rate\":%u,\"wave_frame_id\":%u}}]}",
        TOPIC4_SERVICE_ID,
        s_mean, s_rms, s_p2p,
        s_freq, s_amp, s_hf,
        feat->alarm, (unsigned)feat->sample_rate_hz, (unsigned)feat->frame_id);
    if (len <= 0 || len >= (int)sizeof(g_shared_tx_buf)) {
        return -2;
    }

    int rc = topic4_mqtt_publish_raw_payload(g_shared_tx_buf, len);
    if (rc == 0) {
        printf("[T4][MQTT] pub_feat ok frame=%u mean=%s rms=%s dom_freq=%s hf=%s alarm=%d ok_cnt=%u\r\n",
               (unsigned)feat->frame_id, s_mean, s_rms, s_freq, s_hf,
               feat->alarm, (unsigned)g_pub_ok_count);
    }
    return rc;
}

/* 优化 4：原始波形固定分片编码并复用 g_shared_tx_buf 发送，记录单次发送内存峰值 */
int topic4_mqtt_publish_wave_chunk(uint32_t frame_id,
                                   uint32_t chunk_idx,
                                   uint32_t chunk_total,
                                   const int16_t *samples,
                                   uint32_t sample_cnt)
{
    static const char hex_tbl[] = "0123456789ABCDEF";
    char hex_data[(TOPIC4_WAVE_CHUNK_SAMPLES * 4U) + 4U];
    uint8_t xor_chk = 0U;
    uint32_t pos = 0U;

    if (sample_cnt > TOPIC4_WAVE_CHUNK_SAMPLES) {
        sample_cnt = TOPIC4_WAVE_CHUNK_SAMPLES;
    }
    for (uint32_t i = 0; i < sample_cnt; i++) {
        uint16_t u = (uint16_t)samples[i];
        uint8_t hi = (uint8_t)((u >> 8) & 0xFFU);
        uint8_t lo = (uint8_t)(u & 0xFFU);
        xor_chk ^= hi;
        xor_chk ^= lo;
        hex_data[pos++] = hex_tbl[(hi >> 4) & 0x0FU];
        hex_data[pos++] = hex_tbl[hi & 0x0FU];
        hex_data[pos++] = hex_tbl[(lo >> 4) & 0x0FU];
        hex_data[pos++] = hex_tbl[lo & 0x0FU];
    }
    hex_data[pos++] = ':';
    hex_data[pos++] = hex_tbl[(xor_chk >> 4) & 0x0FU];
    hex_data[pos++] = hex_tbl[xor_chk & 0x0FU];
    hex_data[pos] = '\0';

    int len = snprintf(g_shared_tx_buf, sizeof(g_shared_tx_buf),
        "{\"services\":[{\"service_id\":\"%s\",\"properties\":{"
        "\"wave_frame_id\":%u,\"wave_chunk_idx\":%u,\"wave_chunk_total\":%u,"
        "\"wave_chunk_data\":\"%s\"}}]}",
        TOPIC4_SERVICE_ID, (unsigned)frame_id, (unsigned)chunk_idx,
        (unsigned)chunk_total, hex_data);
    if (len <= 0 || len >= (int)sizeof(g_shared_tx_buf)) {
        g_chunk_fail_count++;
        return -2;
    }

    LOS_MEM_POOL_STATUS st_before, st_after;
    (void)LOS_MemInfoGet(m_aucSysMem0, &st_before);
    int rc = topic4_mqtt_publish_raw_payload(g_shared_tx_buf, len);
    (void)LOS_MemInfoGet(m_aucSysMem0, &st_after);

    if (rc == 0) {
        g_chunk_ok_count++;
        int32_t delta = (int32_t)st_after.uwTotalUsedSize - (int32_t)st_before.uwTotalUsedSize;
        printf("[T4][CHUNK] frame=%u chunk=%u/%u ok len=%d mem_before=%u mem_after=%u delta=%d tx_buf=%p\r\n",
               (unsigned)frame_id, (unsigned)chunk_idx, (unsigned)chunk_total, len,
               (unsigned)st_before.uwTotalUsedSize, (unsigned)st_after.uwTotalUsedSize,
               (int)delta, (void *)g_shared_tx_buf);
    } else {
        g_chunk_fail_count++;
        printf("[T4][CHUNK] frame=%u chunk=%u/%u fail rc=%d\r\n",
               (unsigned)frame_id, (unsigned)chunk_idx, (unsigned)chunk_total, rc);
    }
    return rc;
}

void topic4_mqtt_yield(void)
{
    if (g_mqtt_client != NULL) {
        MQTTClient_yield();
    }
}

uint32_t topic4_mqtt_get_disconnect_count(void)
{
    return g_disconnect_count;
}

uint32_t topic4_mqtt_get_pub_ok_count(void)
{
    return g_pub_ok_count;
}

uint32_t topic4_mqtt_get_pub_fail_count(void)
{
    return g_pub_fail_count;
}

uint32_t topic4_mqtt_get_chunk_ok_count(void)
{
    return g_chunk_ok_count;
}

uint32_t topic4_mqtt_get_chunk_fail_count(void)
{
    return g_chunk_fail_count;
}
