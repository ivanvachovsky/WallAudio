/*
 * MQTT link to a home server, with Home Assistant discovery: the box appears in Home Assistant as one
 * device with volume, mute, room power, EQ preset, radio preset, Bluetooth pairing, now playing,
 * presence, light, temperature, humidity and power readings. No custom integration is needed.
 *
 * Topics:  zumungo/<id>/status    online / offline (retained, last will)
 *          zumungo/<id>/state     JSON with everything (retained)
 *          zumungo/<id>/<x>/set   commands: volume, mute, room, eq, eq_31 ... eq_16000, radio, bt_pair
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "zcore.h"
#include "mqtt_client.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "mqtt";
static esp_mqtt_client_handle_t s_cli;
static volatile bool s_connected;
static volatile bool s_dirty, s_restart, s_reannounce;
static char s_id[24], s_base[48];
static TaskHandle_t s_task;

void zc_notify(void) { s_dirty = true; if (s_task) xTaskNotifyGive(s_task); }
void zc_mqtt_restart(void) { s_restart = true; if (s_task) xTaskNotifyGive(s_task); }
void zc_mqtt_reannounce(void) { s_reannounce = true; if (s_task) xTaskNotifyGive(s_task); }

static void pub(const char *topic, const char *payload, bool retain)
{
    if (s_cli && s_connected) esp_mqtt_client_publish(s_cli, topic, payload, 0, 1, retain);
}

/* ---------- discovery ---------- */
static cJSON *device_block(void)
{
    char name[48];
    zc_full_name(name, sizeof(name));
    cJSON *d = cJSON_CreateObject();
    cJSON *ids = cJSON_AddArrayToObject(d, "identifiers");
    cJSON_AddItemToArray(ids, cJSON_CreateString(s_id));
    uint8_t m[6];                                    /* the Wi-Fi MAC: lets a hub tie this device to its other protocols */
    if (esp_read_mac(m, ESP_MAC_WIFI_STA) == ESP_OK) {
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
        cJSON *conns = cJSON_AddArrayToObject(d, "connections"), *c = cJSON_CreateArray();
        cJSON_AddItemToArray(c, cJSON_CreateString("mac"));
        cJSON_AddItemToArray(c, cJSON_CreateString(mac));
        cJSON_AddItemToArray(conns, c);
    }
    cJSON_AddStringToObject(d, "name", name);
    cJSON_AddStringToObject(d, "manufacturer", "Zumungo");
    cJSON_AddStringToObject(d, "model", zc_product());
    cJSON_AddStringToObject(d, "sw_version", esp_app_get_description()->version);
    return d;
}

static void announce(const char *component, const char *obj, const char *label, cJSON *extra)
{
    char topic[128], st[64], av[64], uid[64];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s/%s/config", component, s_id, obj);
    snprintf(st, sizeof(st), "%s/state", s_base);
    snprintf(av, sizeof(av), "%s/status", s_base);
    snprintf(uid, sizeof(uid), "%s_%s", s_id, obj);
    cJSON *j = extra ? extra : cJSON_CreateObject();
    cJSON_AddStringToObject(j, "name", label);
    cJSON_AddStringToObject(j, "unique_id", uid);
    cJSON_AddStringToObject(j, "object_id", uid);
    cJSON_AddStringToObject(j, "availability_topic", av);
    if (strcmp(component, "button") && strcmp(component, "image")) cJSON_AddStringToObject(j, "state_topic", st);
    cJSON_AddItemToObject(j, "device", device_block());
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (s) { pub(topic, s, true); free(s); }
}

static cJSON *with(const char *k1, const char *v1, const char *k2, const char *v2)
{
    cJSON *j = cJSON_CreateObject();
    if (k1) cJSON_AddStringToObject(j, k1, v1);
    if (k2) cJSON_AddStringToObject(j, k2, v2);
    return j;
}

static void cmd_topic(cJSON *j, const char *x)
{
    char t[96]; snprintf(t, sizeof(t), "%s/%s/set", s_base, x);
    cJSON_AddStringToObject(j, "command_topic", t);
}

static void sensor(const char *obj, const char *label, const char *tmpl, const char *unit, const char *dclass)
{
    cJSON *j = with("value_template", tmpl, unit ? "unit_of_measurement" : NULL, unit);
    if (dclass) cJSON_AddStringToObject(j, "device_class", dclass);
    if (unit) cJSON_AddStringToObject(j, "state_class", "measurement");
    announce("sensor", obj, label, j);
}

static void announce_all(void)
{
    zc_state_t st = {0};
    const zc_platform_t *pf = zc_platform();
    if (pf && pf->get_state) pf->get_state(&st);
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);

    cJSON *j = with("value_template", "{{ value_json.volume }}", "unit_of_measurement", "%");
    cmd_topic(j, "volume");
    cJSON_AddNumberToObject(j, "min", 0); cJSON_AddNumberToObject(j, "max", 100); cJSON_AddNumberToObject(j, "step", 1);
    cJSON_AddStringToObject(j, "icon", "mdi:volume-high");
    announce("number", "volume", "Volume", j);

    j = with("value_template", "{{ value_json.balance }}", "icon", "mdi:pan-horizontal");
    cmd_topic(j, "balance");
    cJSON_AddNumberToObject(j, "min", -100); cJSON_AddNumberToObject(j, "max", 100); cJSON_AddNumberToObject(j, "step", 1);
    cJSON_AddStringToObject(j, "mode", "slider");
    announce("number", "balance", "Balance (left - / right +)", j);

    j = with("value_template", "{{ value_json.max_volume }}", "unit_of_measurement", "%");
    cmd_topic(j, "max_volume");
    cJSON_AddNumberToObject(j, "min", 10); cJSON_AddNumberToObject(j, "max", 100); cJSON_AddNumberToObject(j, "step", 1);
    cJSON_AddStringToObject(j, "mode", "slider");
    cJSON_AddStringToObject(j, "icon", "mdi:volume-high");
    cJSON_AddStringToObject(j, "entity_category", "config");
    announce("number", "max_volume", "Maximum volume", j);

    j = with("value_template", "{{ value_json.muted }}", "icon", "mdi:volume-off");
    cmd_topic(j, "mute");
    cJSON_AddStringToObject(j, "payload_on", "ON"); cJSON_AddStringToObject(j, "payload_off", "OFF");
    cJSON_AddStringToObject(j, "state_on", "ON"); cJSON_AddStringToObject(j, "state_off", "OFF");
    announce("switch", "mute", "Mute", j);

    j = with("value_template", "{{ value_json.room_on }}", "icon", "mdi:speaker");
    cmd_topic(j, "room");
    cJSON_AddStringToObject(j, "payload_on", "ON"); cJSON_AddStringToObject(j, "payload_off", "OFF");
    cJSON_AddStringToObject(j, "state_on", "ON"); cJSON_AddStringToObject(j, "state_off", "OFF");
    announce("switch", "room", "Room on", j);

    j = with("value_template", "{{ value_json.eq }}", "icon", "mdi:equalizer");
    cmd_topic(j, "eq");
    cJSON *o = cJSON_AddArrayToObject(j, "options");
    for (int i = 0; i <= ZC_EQ_CUSTOM; i++) cJSON_AddItemToArray(o, cJSON_CreateString(zc_eq_names[i]));
    announce("select", "eq", "Sound (EQ)", j);

    for (int i = 0; i < ZC_EQ_BANDS; i++) {          /* one slider for each band; "dB" and the frequency in the name tell a card what they are */
        char obj[16], label[24], tmpl[48];
        snprintf(obj, sizeof(obj), "eq_%u", (unsigned)zc_eq_freqs[i]);
        snprintf(label, sizeof(label), "EQ %u Hz", (unsigned)zc_eq_freqs[i]);
        snprintf(tmpl, sizeof(tmpl), "{{ value_json.%s }}", obj);
        j = with("value_template", tmpl, "unit_of_measurement", "dB");
        cmd_topic(j, obj);
        cJSON_AddNumberToObject(j, "min", -12); cJSON_AddNumberToObject(j, "max", 12); cJSON_AddNumberToObject(j, "step", 1);
        cJSON_AddStringToObject(j, "mode", "slider");
        cJSON_AddStringToObject(j, "icon", "mdi:equalizer");
        announce("number", obj, label, j);
    }

    j = with("value_template", "{{ value_json.radio }}", "icon", "mdi:radio");
    cmd_topic(j, "radio");
    o = cJSON_AddArrayToObject(j, "options");
    cJSON_AddItemToArray(o, cJSON_CreateString("Off"));
    for (int i = 0; i < ZC_PRESETS; i++) {
        char opt[48];
        if (c->radio[i].url[0]) snprintf(opt, sizeof(opt), "%d %s", i + 1, c->radio[i].name[0] ? c->radio[i].name : "Station");
        else continue;
        cJSON_AddItemToArray(o, cJSON_CreateString(opt));
    }
    announce("select", "radio", "Radio", j);

    j = cJSON_CreateObject();
    cmd_topic(j, "bt_pair");
    cJSON_AddStringToObject(j, "icon", "mdi:bluetooth-connect");
    announce("button", "bt_pair", "Bluetooth pairing", j);

    {   /* playback buttons: they act on whatever is playing, or played last */
        static const char *const b[][3] = {
            { "play_pause", "Play / pause", "mdi:play-pause" }, { "stop", "Stop", "mdi:stop" },
            { "next", "Next", "mdi:skip-next" }, { "previous", "Previous", "mdi:skip-previous" } };
        for (int i = 0; i < 4; i++) {
            j = cJSON_CreateObject();
            cmd_topic(j, "transport");
            cJSON_AddStringToObject(j, "payload_press", b[i][0]);
            cJSON_AddStringToObject(j, "icon", b[i][2]);
            char obj[24]; snprintf(obj, sizeof(obj), "tr_%s", b[i][0]);
            announce("button", obj, b[i][1], j);
        }
    }
    sensor("playback", "Playback", "{{ value_json.playback }}", NULL, NULL);
    sensor("playing", "Song", "{{ value_json.song }}", NULL, NULL);
    sensor("artist", "Performer", "{{ value_json.artist }}", NULL, NULL);
    sensor("station", "Station", "{{ value_json.station }}", NULL, NULL);
    sensor("album", "Album", "{{ value_json.album }}", NULL, NULL);
    j = cJSON_CreateObject();
    { char t[64]; snprintf(t, sizeof(t), "%s/art", s_base); cJSON_AddStringToObject(j, "url_topic", t); }
    announce("image", "cover", "Album cover", j);
    sensor("source", "Source", "{{ value_json.source }}", NULL, NULL);
    if (st.has_sensors) {
        sensor("temperature", "Temperature", "{{ value_json.temp_c }}", "°C", "temperature");
        sensor("humidity", "Humidity", "{{ value_json.rh }}", "%", "humidity");
        sensor("illuminance", "Light", "{{ value_json.lux }}", "lx", "illuminance");
        j = with("value_template", "{{ value_json.presence }}", "device_class", "occupancy");
        cJSON_AddStringToObject(j, "payload_on", "ON"); cJSON_AddStringToObject(j, "payload_off", "OFF");
        announce("binary_sensor", "presence", "Presence", j);
    }
    if (st.has_power) {
        sensor("supply", "Supply", "{{ value_json.supply_v }}", "V", "voltage");
        sensor("power", "Power", "{{ value_json.power_w }}", "W", "power");
        sensor("amp_temp", "Amplifier temperature", "{{ value_json.amp_temp_c }}", "°C", "temperature");
    }
    sensor("wifi", "Wi-Fi signal", "{{ value_json.rssi }}", "dBm", "signal_strength");
    free(c);
}

/* ---------- state ---------- */
static void publish_state(void)
{
    zc_state_t st = {0};
    st.source = "idle";
    const zc_platform_t *pf = zc_platform();
    if (pf && pf->get_state) pf->get_state(&st);
    zc_radio_status_t *rs = malloc(sizeof(*rs));
    zc_settings_t *c = malloc(sizeof(*c));
    if (!rs || !c) { free(rs); free(c); return; }
    zc_radio_status(rs);
    zc_settings_get(c);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "volume", st.volume);
    cJSON_AddStringToObject(j, "muted", st.muted ? "ON" : "OFF");
    cJSON_AddStringToObject(j, "room_on", st.room_on ? "ON" : "OFF");
    cJSON_AddStringToObject(j, "eq", zc_eq_names[c->eq_preset]);
    for (int i = 0; i < ZC_EQ_BANDS; i++) {                  /* the curve in use, so a preset moves the sliders too */
        char k[16]; snprintf(k, sizeof(k), "eq_%u", (unsigned)zc_eq_freqs[i]);
        cJSON_AddNumberToObject(j, k, c->eq[i]);
    }
    cJSON_AddNumberToObject(j, "balance", c->balance);
    cJSON_AddNumberToObject(j, "max_volume", c->max_volume);
    char radio[48] = "Off";
    if (rs->playing && rs->preset >= 0) snprintf(radio, sizeof(radio), "%d %s", rs->preset + 1, c->radio[rs->preset].name[0] ? c->radio[rs->preset].name : "Station");
    cJSON_AddStringToObject(j, "radio", radio);
    cJSON_AddStringToObject(j, "source", rs->playing ? "radio" : (st.source ? st.source : "idle"));
    cJSON_AddStringToObject(j, "playback", st.playing ? "playing" : (st.ctl_source && st.ctl_source[0]) ? "paused" : "idle");
    cJSON_AddStringToObject(j, "control_source", st.ctl_source ? st.ctl_source : "");
    cJSON_AddStringToObject(j, "song", rs->playing ? rs->song : st.title);
    cJSON_AddStringToObject(j, "artist", rs->playing ? rs->artist : st.artist);
    cJSON_AddStringToObject(j, "station", rs->playing ? rs->station : "");
    cJSON_AddStringToObject(j, "album", rs->playing ? rs->album : st.album);
    static char last_art[200] = "\x01";                       /* publish the cover address only when it changes */
    const char *art = rs->playing ? rs->art : st.art;
    if (strcmp(last_art, art)) {
        char t[64]; snprintf(t, sizeof(t), "%s/art", s_base);
        pub(t, art, true);
        strlcpy(last_art, art, sizeof(last_art));
    }
    if (st.has_sensors) {
        cJSON_AddNumberToObject(j, "temp_c", (int)(st.temp_c * 10 + (st.temp_c >= 0 ? 0.5f : -0.5f)) / 10.0);
        cJSON_AddNumberToObject(j, "rh", (int)(st.rh + 0.5f));
        cJSON_AddNumberToObject(j, "lux", (int)(st.lux + 0.5f));
        cJSON_AddStringToObject(j, "presence", st.presence ? "ON" : "OFF");
    }
    if (st.has_power) {
        cJSON_AddNumberToObject(j, "supply_v", (int)(st.supply_v * 10 + 0.5f) / 10.0);
        cJSON_AddNumberToObject(j, "power_w", (int)(st.supply_v * st.current_a + 0.5f));
        cJSON_AddNumberToObject(j, "amp_temp_c", (int)(st.amp_temp_c + 0.5f));
    }
    cJSON_AddNumberToObject(j, "rssi", zc_wifi_rssi());
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    free(rs); free(c);
    if (s) {
        char t[64]; snprintf(t, sizeof(t), "%s/state", s_base);
        pub(t, s, true);
        free(s);
    }
}

/* ---------- commands ---------- */
static void on_command(const char *what, const char *v)
{
    const zc_platform_t *pf = zc_platform();
    ESP_LOGI(TAG, "command %s = %s", what, v);
    if (!strcmp(what, "volume") && pf->set_volume) pf->set_volume(atoi(v));
    else if (!strcmp(what, "mute") && pf->set_mute) pf->set_mute(!strcmp(v, "ON"));
    else if (!strcmp(what, "room") && pf->set_room_on) pf->set_room_on(!strcmp(v, "ON"));
    else if (!strcmp(what, "bt_pair") && pf->bt_pair) pf->bt_pair();
    else if (!strcmp(what, "transport") && pf->transport) {
        /* play_pause, play, pause, stop, next, previous; or "seek 30000", "shuffle 1", "repeat 2" */
        static const char *tn[] = { "play_pause", "play", "pause", "stop", "next", "previous", "shuffle", "repeat", "seek" };
        char w[16]; int32_t arg = 0;
        const char *sp = strchr(v, ' ');
        size_t n = sp ? (size_t)(sp - v) : strlen(v);
        if (n >= sizeof(w)) n = sizeof(w) - 1;
        memcpy(w, v, n); w[n] = 0;
        if (sp) arg = atoi(sp + 1);
        for (int i = 0; i < (int)(sizeof(tn) / sizeof(tn[0])); i++)
            if (!strcmp(w, tn[i])) { pf->transport((zc_transport_t)i, arg); break; }
    }
    else if (!strcmp(what, "max_volume")) {
        zc_settings_t *c = malloc(sizeof(*c));
        if (!c) return;
        zc_settings_get(c);
        int m = atoi(v); c->max_volume = (uint8_t)(m < 10 ? 10 : m > 100 ? 100 : m);
        zc_settings_set(c);
        free(c);
    }
    else if (!strcmp(what, "balance")) {
        zc_settings_t *c = malloc(sizeof(*c));
        if (!c) return;
        zc_settings_get(c);
        int b = atoi(v); c->balance = (int8_t)(b < -100 ? -100 : b > 100 ? 100 : b);
        zc_settings_set(c);
        free(c);
    }
    else if (!strcmp(what, "radio")) {
        if (!strcmp(v, "Off")) zc_radio_stop();
        else zc_radio_play_preset(atoi(v) - 1);              /* "3 Jazz24" -> preset 3 */
    } else if (!strcmp(what, "eq")) {
        for (int i = 0; i <= ZC_EQ_CUSTOM; i++) {
            if (strcmp(v, zc_eq_names[i])) continue;
            zc_settings_t *c = malloc(sizeof(*c));
            if (!c) return;
            zc_settings_get(c);
            c->eq_preset = i;                                 /* "Custom" keeps the saved custom bands */
            zc_settings_set(c);
            free(c);
            break;
        }
    } else if (!strncmp(what, "eq_", 3)) {                    /* one band: "eq_1000" = -3 */
        char *end; const long f = strtol(what + 3, NULL, 10);
        float w = strtof(v, &end);
        if (end == v || !(w >= -100 && w <= 100)) return;
        int db = (int)(w + (w < 0 ? -0.5f : 0.5f));
        db = db < -12 ? -12 : db > 12 ? 12 : db;
        for (int i = 0; i < ZC_EQ_BANDS; i++) {
            if (zc_eq_freqs[i] != f) continue;
            zc_settings_t *c = malloc(sizeof(*c));
            if (!c) return;
            zc_settings_get(c);
            /* Already there: nothing to do. zc_settings_set() takes "Custom with the same curve" for "back to the saved
               Custom curve", so setting a band to the value it has would replace the other nine. */
            if (c->eq[i] != db) { c->eq[i] = (int8_t)db; c->eq_preset = ZC_EQ_CUSTOM; zc_settings_set(c); }
            free(c);
            break;
        }
    }
    zc_notify();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED: {
        s_connected = true;
        ESP_LOGI(TAG, "connected to the home server");
        char t[64];
        snprintf(t, sizeof(t), "%s/status", s_base); pub(t, "online", true);
        snprintf(t, sizeof(t), "%s/+/set", s_base); esp_mqtt_client_subscribe(s_cli, t, 1);
        esp_mqtt_client_subscribe(s_cli, "homeassistant/status", 1);   /* HA restarted: announce again */
        announce_all();
        zc_notify();
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) ESP_LOGW(TAG, "home server link lost");
        s_connected = false;
        break;
    case MQTT_EVENT_DATA: {
        char topic[96], val[64];
        int tl = e->topic_len < (int)sizeof(topic) - 1 ? e->topic_len : (int)sizeof(topic) - 1;
        int vl = e->data_len < (int)sizeof(val) - 1 ? e->data_len : (int)sizeof(val) - 1;
        memcpy(topic, e->topic, tl); topic[tl] = 0;
        memcpy(val, e->data, vl); val[vl] = 0;
        if (!strcmp(topic, "homeassistant/status")) { if (!strcmp(val, "online")) { announce_all(); zc_notify(); } break; }
        size_t bl = strlen(s_base);
        if (strncmp(topic, s_base, bl) || topic[bl] != '/') break;
        char *what = topic + bl + 1, *slash = strchr(what, '/');
        if (!slash || strcmp(slash, "/set")) break;
        *slash = 0;
        on_command(what, val);
        break;
    }
    case MQTT_EVENT_ERROR:
        if (e->error_handle && e->error_handle->connect_return_code)
            ESP_LOGW(TAG, "home server refused the login (code %d): check user and password", e->error_handle->connect_return_code);
        break;
    default: break;
    }
}

static void stop_client(void)
{
    if (!s_cli) return;
    if (s_connected) { char t[64]; snprintf(t, sizeof(t), "%s/status", s_base); pub(t, "offline", true); }
    esp_mqtt_client_stop(s_cli);
    esp_mqtt_client_destroy(s_cli);
    s_cli = NULL;
    s_connected = false;
}

static void start_client(void)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);
    if (!c->mqtt_uri[0]) { free(c); ESP_LOGI(TAG, "no home server set: standalone"); return; }
    static char uri[112], user[33], pass[65], lwt[64];
    strlcpy(uri, c->mqtt_uri, sizeof(uri));
    if (strncmp(uri, "mqtt", 4)) { char t[112]; snprintf(t, sizeof(t), "mqtt://%s", c->mqtt_uri); strlcpy(uri, t, sizeof(uri)); }
    strlcpy(user, c->mqtt_user, sizeof(user));
    strlcpy(pass, c->mqtt_pass, sizeof(pass));
    free(c);
    snprintf(lwt, sizeof(lwt), "%s/status", s_base);
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = uri,
        .credentials.username = user[0] ? user : NULL,
        .credentials.authentication.password = pass[0] ? pass : NULL,
        .credentials.client_id = s_id,
        .session.last_will = { .topic = lwt, .msg = "offline", .qos = 1, .retain = 1 },
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 5000,
        .buffer.size = 2048,
        .task.stack_size = 6144,
    };
    s_cli = esp_mqtt_client_init(&cfg);
    if (!s_cli) { ESP_LOGE(TAG, "bad home server address \"%s\"", uri); return; }
    esp_mqtt_client_register_event(s_cli, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_mqtt_client_start(s_cli);
    ESP_LOGI(TAG, "home server %s", uri);
}

/* Publishes changes at most every 0.5 s, and everything every 30 s. */
static void mqtt_task(void *arg)
{
    int64_t last_pub = 0;
    start_client();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (s_restart) { s_restart = false; stop_client(); start_client(); }
        int64_t now = esp_timer_get_time();
        if (!s_connected) continue;
        if (s_reannounce) { s_reannounce = false; announce_all(); }
        if ((s_dirty && now - last_pub > 500000) || now - last_pub > 30000000) {
            if (now - last_pub < 500000) { vTaskDelay(pdMS_TO_TICKS(500 - (now - last_pub) / 1000)); now = esp_timer_get_time(); }
            s_dirty = false;
            last_pub = now;
            publish_state();
        }
    }
}

void zc_mqtt_start(void)
{
    zc_device_id(s_id, sizeof(s_id));
    snprintf(s_base, sizeof(s_base), "zumungo/%s", s_id + 8);    /* zumungo/a1b2c3 */
    xTaskCreate(mqtt_task, "zc_mqtt", 6144, NULL, 5, &s_task);
}
