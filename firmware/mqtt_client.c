#include "ipc365_common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static pthread_t g_mqtt_thread;
static volatile int g_mqtt_reconnect_req = 0;
static volatile int g_mqtt_publish_now = 0;

static int mqtt_send_raw(int sock, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len && g_running) {
        struct pollfd pfd = { .fd = sock, .events = POLLOUT };
        int pr = poll(&pfd, 1, 3000);
        if (pr <= 0) return -1;
        ssize_t n = send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static size_t encode_rem_len(uint8_t *dst, size_t val) {
    size_t idx = 0;
    do {
        uint8_t b = (uint8_t)(val % 128);
        val /= 128;
        if (val > 0) b |= 0x80;
        dst[idx++] = b;
    } while (val > 0 && idx < 4);
    return idx;
}

static size_t put_mqtt_str(uint8_t *dst, const char *s) {
    size_t l = strlen(s);
    dst[0] = (uint8_t)(l >> 8);
    dst[1] = (uint8_t)(l & 0xFF);
    memcpy(dst + 2, s, l);
    return l + 2;
}

static int mqtt_publish(int sock, const char *topic, const char *payload, int retain) {
    size_t tlen = strlen(topic);
    size_t plen = strlen(payload);
    size_t rem = 2 + tlen + plen;
    uint8_t hdr[8];
    hdr[0] = (uint8_t)(0x30 | (retain ? 0x01 : 0x00));
    size_t rlen = encode_rem_len(hdr + 1, rem);
    uint8_t *pkt = (uint8_t *)malloc(1 + rlen + rem);
    if (!pkt) return -1;
    memcpy(pkt, hdr, 1 + rlen);
    size_t pos = 1 + rlen;
    pos += put_mqtt_str(pkt + pos, topic);
    memcpy(pkt + pos, payload, plen);
    pos += plen;
    int rc = mqtt_send_raw(sock, pkt, pos);
    free(pkt);
    return rc;
}

static int mqtt_subscribe(int sock, uint16_t mid, const char *topic) {
    size_t tlen = strlen(topic);
    size_t rem = 2 + 2 + tlen + 1;
    uint8_t buf[256];
    if (rem + 5 > sizeof(buf)) return -1;
    buf[0] = 0x82;
    size_t rlen = encode_rem_len(buf + 1, rem);
    size_t pos = 1 + rlen;
    buf[pos++] = (uint8_t)(mid >> 8);
    buf[pos++] = (uint8_t)(mid & 0xFF);
    pos += put_mqtt_str(buf + pos, topic);
    buf[pos++] = 0x00; /* QoS 0 */
    return mqtt_send_raw(sock, buf, pos);
}

static int mqtt_connect(int sock, const char *client_id, const char *user, const char *pass,
                        const char *lwt_topic) {
    uint8_t body[512];
    size_t pos = 0;
    /* Protocol Name "MQTT" + Level 4 */
    pos += put_mqtt_str(body + pos, "MQTT");
    body[pos++] = 0x04;
    uint8_t flags = 0x02 | 0x04 | 0x20; /* CleanSession | WillFlag | WillRetain */
    if (user && user[0]) flags |= 0x80;
    if (pass && pass[0]) flags |= 0x40;
    body[pos++] = flags;
    body[pos++] = 0x00;
    body[pos++] = 60; /* KeepAlive 60s */
    pos += put_mqtt_str(body + pos, client_id);
    pos += put_mqtt_str(body + pos, lwt_topic);
    pos += put_mqtt_str(body + pos, "offline");
    if (user && user[0]) pos += put_mqtt_str(body + pos, user);
    if (pass && pass[0]) pos += put_mqtt_str(body + pos, pass);

    uint8_t hdr[8];
    hdr[0] = 0x10;
    size_t rlen = encode_rem_len(hdr + 1, pos);
    if (mqtt_send_raw(sock, hdr, 1 + rlen) != 0) return -1;
    if (mqtt_send_raw(sock, body, pos) != 0) return -1;

    /* Read CONNACK (4 bytes) */
    uint8_t ack[4];
    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    if (poll(&pfd, 1, 5000) <= 0) return -1;
    if (recv(sock, ack, 4, MSG_WAITALL) != 4) return -1;
    if (ack[0] != 0x20 || ack[1] != 0x02 || ack[3] != 0x00) return -1;
    return 0;
}

static void publish_ha_discovery(int sock, const char *pfx, const char *dev_name, const char *ip) {
    char dev[320];
    snprintf(dev, sizeof(dev),
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"IPC365 / Allwinner\",\"mdl\":\"V851SE 3-Lens CFW\",\"sw\":\"%s\",\"cu\":\"http://%s\"}",
        pfx, dev_name, CFW_VERSION, ip[0] ? ip : "192.168.3.23");

    char topic[160], payload[1024];

    /* 1. White LED Light with brightness */
    snprintf(topic, sizeof(topic), "homeassistant/light/%s/white_led/config", pfx);
    snprintf(payload, sizeof(payload),
        "{\"name\":\"LED Branco\",\"uniq_id\":\"%s_led\",\"avty_t\":\"%s/status\","
        "\"stat_t\":\"%s/state\",\"stat_val_tpl\":\"{{ 'ON' if value_json.led_pct > 0 else 'OFF' }}\","
        "\"cmd_t\":\"%s/cmd/led\",\"bri_stat_t\":\"%s/state\",\"bri_val_tpl\":\"{{ value_json.led_pct }}\","
        "\"bri_cmd_t\":\"%s/cmd/led\",\"bri_scl\":100,%s}",
        pfx, pfx, pfx, pfx, pfx, pfx, dev);
    mqtt_publish(sock, topic, payload, 1);

    /* 2. Switches: IR, Recording, Privacy, Siren, Alarm Armed, Auto-Floodlight, Patrol */
    struct { const char *id; const char *name; const char *icon; const char *jkey; } sws[] = {
        { "ir_led",      "LED Infravermelho (IR)",             "mdi:led-variant-on",    "ir_on" },
        { "recording",   "Gravação Cartão SD",                 "mdi:record-rec",        "recording" },
        { "block_cloud", "Modo Privacidade (Bloquear Nuvem)",  "mdi:cloud-off-outline", "block_cloud" },
        { "siren",       "Sirene de Alarme",                   "mdi:bullhorn",          "siren" },
        { "alarm_armed", "Alarme Armado (Auto-Sirene)",        "mdi:shield-alert",      "motion_siren" },
        { "auto_flood",  "Holofote Automático (Movimento)",    "mdi:spotlight-beam",    "motion_floodlight" },
        { "ptz_patrol",  "PTZ Modo Patrulha",                  "mdi:autorenew",         "ptz_patrol" },
    };
    for (int i = 0; i < 7; i++) {
        snprintf(topic, sizeof(topic), "homeassistant/switch/%s/%s/config", pfx, sws[i].id);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"ic\":\"%s\",\"avty_t\":\"%s/status\","
            "\"stat_t\":\"%s/state\",\"val_tpl\":\"{{ 'ON' if value_json.%s else 'OFF' }}\","
            "\"cmd_t\":\"%s/cmd/%s\",%s}",
            sws[i].name, pfx, sws[i].id, sws[i].icon, pfx, pfx, sws[i].jkey, pfx, sws[i].id, dev);
        mqtt_publish(sock, topic, payload, 1);
    }

    /* 2b. Binary Sensor: Motion Detection */
    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/motion/config", pfx);
    snprintf(payload, sizeof(payload),
        "{\"name\":\"Movimento\",\"uniq_id\":\"%s_motion\",\"dev_cla\":\"motion\","
        "\"avty_t\":\"%s/status\",\"stat_t\":\"%s/state\","
        "\"val_tpl\":\"{{ 'ON' if value_json.motion else 'OFF' }}\",%s}",
        pfx, pfx, pfx, dev);
    mqtt_publish(sock, topic, payload, 1);

    /* 3. Selects: Night Mode & IR-Cut */
    snprintf(topic, sizeof(topic), "homeassistant/select/%s/night_mode/config", pfx);
    snprintf(payload, sizeof(payload),
        "{\"name\":\"Modo Noturno\",\"uniq_id\":\"%s_night_mode\",\"ic\":\"mdi:theme-light-dark\","
        "\"avty_t\":\"%s/status\",\"stat_t\":\"%s/state\",\"val_tpl\":\"{{ value_json.night_mode }}\","
        "\"cmd_t\":\"%s/cmd/night_mode\",\"ops\":[\"manual\",\"auto\",\"day\",\"night\",\"color_night\"],%s}",
        pfx, pfx, pfx, pfx, dev);
    mqtt_publish(sock, topic, payload, 1);

    snprintf(topic, sizeof(topic), "homeassistant/select/%s/ircut/config", pfx);
    snprintf(payload, sizeof(payload),
        "{\"name\":\"Filtro IR-Cut\",\"uniq_id\":\"%s_ircut\",\"ic\":\"mdi:camera-iris\","
        "\"avty_t\":\"%s/status\",\"stat_t\":\"%s/state\",\"val_tpl\":\"{{ value_json.ircut }}\","
        "\"cmd_t\":\"%s/cmd/ircut\",\"ops\":[\"day\",\"night\"],%s}",
        pfx, pfx, pfx, pfx, dev);
    mqtt_publish(sock, topic, payload, 1);

    /* 4. Buttons: PTZ, Home, Ding-Dong, Reboot */
    struct { const char *id; const char *name; const char *icon; const char *cmd; } btns[] = {
        { "ptz_left",  "PTZ Esquerda",       "mdi:arrow-left-bold",  "ptz/left" },
        { "ptz_right", "PTZ Direita",        "mdi:arrow-right-bold", "ptz/right" },
        { "ptz_up",    "PTZ Cima",           "mdi:arrow-up-bold",    "ptz/up" },
        { "ptz_down",  "PTZ Baixo",          "mdi:arrow-down-bold",  "ptz/down" },
        { "ptz_stop",  "PTZ Parar",          "mdi:stop",             "ptz/stop" },
        { "ptz_home",  "PTZ Posição Home",   "mdi:home-circle",      "ptz/home" },
        { "dingdong",  "Campainha Ding-Dong","mdi:bell-ring",        "audio/dingdong" },
        { "reboot",    "Reiniciar Câmera",   "mdi:restart",          "reboot" },
    };
    for (int i = 0; i < 8; i++) {
        snprintf(topic, sizeof(topic), "homeassistant/button/%s/%s/config", pfx, btns[i].id);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"ic\":\"%s\",\"avty_t\":\"%s/status\","
            "\"cmd_t\":\"%s/cmd/%s\",%s}",
            btns[i].name, pfx, btns[i].id, btns[i].icon, pfx, pfx, btns[i].cmd, dev);
        mqtt_publish(sock, topic, payload, 1);
    }

    /* 5. Sensors */
    struct { const char *id; const char *name; const char *unit; const char *dc; const char *ic; const char *tpl; } sens[] = {
        { "ldr",    "Luminosidade (LDR)", "",    "",            "mdi:brightness-6",  "{{ value_json.ldr }}" },
        { "temp",   "Temperatura SoC",    "°C",  "temperature", "mdi:thermometer",   "{{ value_json.temp_c }}" },
        { "sd_pct", "Cartão SD Usado",    "%",   "",            "mdi:micro-sd",      "{{ value_json.sd_pct }}" },
        { "ram_mb", "RAM Livre",          "MB",  "",            "mdi:memory",        "{{ value_json.ram_avail_mb }}" },
        { "fps0",   "FPS Lente 1 (PTZ)",  "fps", "",            "mdi:cctv",          "{{ value_json.fps0 }}" },
        { "fps1",   "FPS Lente 2",        "fps", "",            "mdi:cctv",          "{{ value_json.fps1 }}" },
        { "fps2",   "FPS Lente 3",        "fps", "",            "mdi:cctv",          "{{ value_json.fps2 }}" },
    };
    for (int i = 0; i < 7; i++) {
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", pfx, sens[i].id);
        if (sens[i].dc[0]) {
            snprintf(payload, sizeof(payload),
                "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"unit_of_meas\":\"%s\",\"dev_cla\":\"%s\","
                "\"ic\":\"%s\",\"avty_t\":\"%s/status\",\"stat_t\":\"%s/state\",\"val_tpl\":\"%s\",%s}",
                sens[i].name, pfx, sens[i].id, sens[i].unit, sens[i].dc, sens[i].ic, pfx, pfx, sens[i].tpl, dev);
        } else {
            snprintf(payload, sizeof(payload),
                "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"unit_of_meas\":\"%s\","
                "\"ic\":\"%s\",\"avty_t\":\"%s/status\",\"stat_t\":\"%s/state\",\"val_tpl\":\"%s\",%s}",
                sens[i].name, pfx, sens[i].id, sens[i].unit, sens[i].ic, pfx, pfx, sens[i].tpl, dev);
        }
        mqtt_publish(sock, topic, payload, 1);
    }
}

static void publish_state_json(int sock, const char *pfx) {
    hw_status_t st;
    hw_read_status(&st);
    double fps[3] = {0};
    for (int i = 0; i < 3; i++) channel_get_stats(i, &fps[i], NULL, NULL, NULL, NULL);

    char night_mode[16];
    int m_siren = 0, m_flood = 0, patrol = 0;
    pthread_mutex_lock(&g_cfg_lock);
    snprintf(night_mode, sizeof(night_mode), "%s", g_cfg.night_mode);
    m_siren = g_cfg.motion_siren;
    m_flood = g_cfg.motion_floodlight;
    patrol = g_cfg.ptz_patrol_enabled;
    pthread_mutex_unlock(&g_cfg_lock);

    char topic[128], payload[768];
    snprintf(topic, sizeof(topic), "%s/state", pfx);
    snprintf(payload, sizeof(payload),
        "{\"led_pct\":%d,\"ir_on\":%s,\"ircut\":\"%s\",\"night_mode\":\"%s\","
        "\"recording\":%s,\"block_cloud\":%s,\"siren\":%s,\"motion\":%s,"
        "\"motion_siren\":%s,\"motion_floodlight\":%s,\"ptz_patrol\":%s,"
        "\"ldr\":%d,\"temp_c\":%.1f,\"sd_pct\":%d,\"ram_avail_mb\":%.1f,"
        "\"fps0\":%.1f,\"fps1\":%.1f,\"fps2\":%.1f,\"source\":\"%s\"}",
        st.led_pct, st.ir_on ? "true" : "false",
        st.ircut_day == 0 ? "night" : "day", night_mode,
        hw_get_recording() ? "true" : "false",
        hw_get_block_cloud() ? "true" : "false",
        st.siren_active ? "true" : "false",
        st.motion_active ? "true" : "false",
        m_siren ? "true" : "false",
        m_flood ? "true" : "false",
        patrol ? "true" : "false",
        st.ldr, st.temp_c[0], st.sd_used_pct,
        (double)st.mem_avail_kb / 1024.0,
        fps[0], fps[1], fps[2], st.source_mode);
    mqtt_publish(sock, topic, payload, 0);
}

static void handle_mqtt_cmd(const char *pfx, const char *topic, const char *val) {
    char cmd_pfx[96];
    snprintf(cmd_pfx, sizeof(cmd_pfx), "%s/cmd/", pfx);
    if (strncmp(topic, cmd_pfx, strlen(cmd_pfx)) != 0) return;
    const char *sub = topic + strlen(cmd_pfx);

    if (strcmp(sub, "led") == 0) {
        if (strcasecmp(val, "ON") == 0) hw_set_led(100);
        else if (strcasecmp(val, "OFF") == 0) hw_set_led(0);
        else hw_set_led(atoi(val));
    } else if (strcmp(sub, "ir_led") == 0) {
        hw_set_ir(strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
    } else if (strcmp(sub, "ircut") == 0) {
        hw_set_ircut(strcasecmp(val, "day") == 0);
    } else if (strcmp(sub, "night_mode") == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        snprintf(g_cfg.night_mode, sizeof(g_cfg.night_mode), "%.15s", val);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        if (strcmp(val, "day") == 0) { hw_set_ir(0); hw_set_led(0); hw_set_ircut(1); }
        else if (strcmp(val, "night") == 0) { hw_set_led(0); hw_set_ircut(0); hw_set_ir(1); }
    } else if (strcmp(sub, "recording") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        hw_set_recording(en);
        pthread_mutex_lock(&g_cfg_lock);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
    } else if (strcmp(sub, "block_cloud") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        hw_set_block_cloud(en);
        pthread_mutex_lock(&g_cfg_lock);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
    } else if (strcmp(sub, "siren") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        audio_siren_set(en, 15);
    } else if (strcmp(sub, "alarm_armed") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        pthread_mutex_lock(&g_cfg_lock);
        g_cfg.motion_siren = en;
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
    } else if (strcmp(sub, "auto_flood") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        pthread_mutex_lock(&g_cfg_lock);
        g_cfg.motion_floodlight = en;
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
    } else if (strcmp(sub, "ptz_patrol") == 0) {
        int en = (strcasecmp(val, "ON") == 0 || strcmp(val, "1") == 0);
        pthread_mutex_lock(&g_cfg_lock);
        g_cfg.ptz_patrol_enabled = en;
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
    } else if (strcmp(sub, "ptz/home") == 0) {
        hw_ptz_goto_home();
    } else if (strncmp(sub, "audio/", 6) == 0) {
        audio_play_builtin(sub + 6);
    } else if (strncmp(sub, "ptz/", 4) == 0) {
        hw_ptz_move(sub + 4, 100, 4, 0);
    } else if (strcmp(sub, "reboot") == 0) {
        sync();
        if (system("reboot") != 0) {}
    }
    g_mqtt_publish_now = 1;
}

static void *mqtt_worker_thread(void *arg) {
    (void)arg;
    while (g_running) {
        cfw_config_t c;
        pthread_mutex_lock(&g_cfg_lock);
        c = g_cfg;
        pthread_mutex_unlock(&g_cfg_lock);
        g_mqtt_reconnect_req = 0;

        if (!c.mqtt_enabled || !c.mqtt_host[0]) {
            for (int i = 0; i < 20 && g_running && !g_mqtt_reconnect_req; i++) usleep(250000);
            continue;
        }

        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port_s[16];
        snprintf(port_s, sizeof(port_s), "%d", c.mqtt_port > 0 ? c.mqtt_port : 1883);
        if (getaddrinfo(c.mqtt_host, port_s, &hints, &res) != 0 || !res) {
            usleep(5000000);
            continue;
        }

        int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock < 0 || connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
            if (sock >= 0) close(sock);
            freeaddrinfo(res);
            for (int i = 0; i < 20 && g_running && !g_mqtt_reconnect_req; i++) usleep(250000);
            continue;
        }
        freeaddrinfo(res);

        char lwt[96], cid[96];
        snprintf(lwt, sizeof(lwt), "%s/status", c.mqtt_prefix);
        snprintf(cid, sizeof(cid), "%s_cam", c.mqtt_prefix);

        if (mqtt_connect(sock, cid, c.mqtt_user, c.mqtt_pass, lwt) != 0) {
            close(sock);
            for (int i = 0; i < 20 && g_running && !g_mqtt_reconnect_req; i++) usleep(250000);
            continue;
        }

        cfw_log("[MQTT] Connected to %s:%d (prefix=%s)", c.mqtt_host, c.mqtt_port, c.mqtt_prefix);
        mqtt_publish(sock, lwt, "online", 1);

        hw_status_t st;
        hw_read_status(&st);
        publish_ha_discovery(sock, c.mqtt_prefix, c.device_name, st.ip_addr);

        char sub_topic[128];
        snprintf(sub_topic, sizeof(sub_topic), "%s/cmd/#", c.mqtt_prefix);
        mqtt_subscribe(sock, 1, sub_topic);
        publish_state_json(sock, c.mqtt_prefix);

        uint64_t last_state_us = monotonic_us();
        uint64_t last_ping_us = monotonic_us();
        uint8_t rbuf[1024];

        while (g_running && !g_mqtt_reconnect_req) {
            struct pollfd pfd = { .fd = sock, .events = POLLIN };
            int pr = poll(&pfd, 1, 300);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr > 0) {
                ssize_t n = recv(sock, rbuf, sizeof(rbuf), 0);
                if (n <= 0) break;
                size_t pos = 0;
                while (pos + 2 <= (size_t)n) {
                    uint8_t ptype = rbuf[pos] & 0xF0;
                    size_t mult = 1, rem = 0, idx = pos + 1;
                    while (idx < (size_t)n) {
                        uint8_t b = rbuf[idx++];
                        rem += (size_t)(b & 0x7F) * mult;
                        if (!(b & 0x80)) break;
                        mult *= 128;
                    }
                    if (idx + rem > (size_t)n) break;
                    if (ptype == 0x30 && rem >= 2) {
                        size_t tl = ((size_t)rbuf[idx] << 8) | rbuf[idx + 1];
                        if (2 + tl <= rem) {
                            char tstr[160], vstr[160];
                            size_t ctl = tl < sizeof(tstr) - 1 ? tl : sizeof(tstr) - 1;
                            memcpy(tstr, rbuf + idx + 2, ctl);
                            tstr[ctl] = '\0';
                            size_t vl = rem - 2 - tl;
                            size_t cvl = vl < sizeof(vstr) - 1 ? vl : sizeof(vstr) - 1;
                            memcpy(vstr, rbuf + idx + 2 + tl, cvl);
                            vstr[cvl] = '\0';
                            handle_mqtt_cmd(c.mqtt_prefix, tstr, vstr);
                        }
                    }
                    pos = idx + rem;
                }
            }

            uint64_t now = monotonic_us();
            if (g_mqtt_publish_now || (now - last_state_us >= 10000000ULL)) {
                g_mqtt_publish_now = 0;
                last_state_us = now;
                publish_state_json(sock, c.mqtt_prefix);
            }
            if (now - last_ping_us >= 30000000ULL) {
                last_ping_us = now;
                uint8_t ping[2] = {0xC0, 0x00};
                if (mqtt_send_raw(sock, ping, 2) != 0) break;
            }
        }
        close(sock);
        cfw_log("[MQTT] Disconnected, retrying in 5s...");
        for (int i = 0; i < 20 && g_running && !g_mqtt_reconnect_req; i++) usleep(250000);
    }
    return NULL;
}

int mqtt_client_start(void) {
    return pthread_create(&g_mqtt_thread, NULL, mqtt_worker_thread, NULL);
}

void mqtt_trigger_reconnect(void) {
    g_mqtt_reconnect_req = 1;
}

void mqtt_publish_state_now(void) {
    g_mqtt_publish_now = 1;
}
