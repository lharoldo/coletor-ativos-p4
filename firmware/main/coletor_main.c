/*
 * coletor-ativos-p4 — inventário de rede passivo + ativo em ESP32-P4 com Ethernet.
 *
 * - Escuta L2 (promíscua): toda origem MAC vista vira um ativo; conta protocolos.
 * - Varredura ARP da sub-rede inteira e PROFINET DCP Identify-All (EtherType 0x8892).
 * - Publica JSON por MQTT:  coletor/<id>/{status,trafego,ativos,novo}; ouve coletor/<id>/cmd.
 * - Atualização pela rede: POST /ota com cabeçalho X-Token; volta sozinho se a imagem nova não pegar IP.
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include "sdkconfig.h"

static const char *TAG = "coletor";

#define MAX_ATIVOS 512
#define HASH_N     1024            /* potência de 2, > MAX_ATIVOS */
#define POR_MSG    25
#define ESPERA_MX  pdMS_TO_TICKS(20)  /* 2 tiques a 100 Hz; abaixo de 10 ms daria zero */
#define BASE       "coletor/" CONFIG_COLETOR_ID

typedef struct {
    uint8_t  mac[6];
    uint32_t ip;                   /* ordem de rede; 0 = não sabe */
    uint32_t quadros;
    uint64_t bytes;
    int64_t  visto_us;
    uint32_t protos;               /* bits P_* */
    char     nome[32];             /* DHCP opção 12 */
    char     pn[32];               /* nome da estação PROFINET */
} ativo_t;

enum { P_ARP, P_IP4, P_IP6, P_DHCP, P_MDNS, P_SSDP, P_PN, P_LLDP, P_OUTRO, P_N };
static const char *PNOME[P_N] = {"arp", "ipv4", "ipv6", "dhcp", "mdns", "ssdp", "profinet", "lldp", "outro"};

static ativo_t *s_at;              /* PSRAM */
static int      s_n;
static int16_t  s_hash[HASH_N];
static uint32_t s_proto[P_N], s_quadros, s_bcast, s_mcast, s_perdidos;
static uint64_t s_bytes;
static SemaphoreHandle_t s_mx;
static QueueHandle_t s_novos;

static esp_eth_handle_t s_eth;
static esp_netif_t *s_netif;
static uint8_t s_mac[6];
static volatile uint32_t s_ip, s_mask;
static volatile bool s_mqtt_ok, s_varrer;
static esp_mqtt_client_handle_t s_mqtt;
static uint32_t s_varreduras;

static inline uint16_t be16(const uint8_t *p) { return p[0] << 8 | p[1]; }

/* ---------- tabela de ativos (chamar com s_mx) ---------- */
static ativo_t *acha(const uint8_t *mac)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 6; i++) h = (h ^ mac[i]) * 16777619u;
    for (uint32_t i = h & (HASH_N - 1);; i = (i + 1) & (HASH_N - 1)) {
        if (s_hash[i] < 0) {
            if (s_n >= MAX_ATIVOS) return NULL;
            ativo_t *a = &s_at[s_n];
            memset(a, 0, sizeof *a);
            memcpy(a->mac, mac, 6);
            s_hash[i] = s_n;
            int idx = s_n++;
            xQueueSend(s_novos, &idx, 0);
            return a;
        }
        if (!memcmp(s_at[s_hash[i]].mac, mac, 6)) return &s_at[s_hash[i]];
    }
}

static bool ip_local(uint32_t ip) { return ip && s_mask && (ip & s_mask) == (s_ip & s_mask); }

/* copia só caracteres imprimíveis e seguros para JSON */
static void copia_txt(char *d, size_t cap, const uint8_t *s, size_t n)
{
    size_t j = 0;
    for (size_t i = 0; i < n && j + 1 < cap; i++)
        if (s[i] >= 0x20 && s[i] < 0x7f && s[i] != '"' && s[i] != '\\') d[j++] = s[i];
    d[j] = 0;
}

static void le_dhcp(ativo_t *a, const uint8_t *p, size_t n)
{
    if (n < 241 || p[0] != 1 || memcmp(p + 28, a->mac, 6)) return;
    for (size_t i = 240; i + 1 < n && p[i] != 255;) {
        if (p[i] == 0) { i++; continue; }
        size_t l = p[i + 1];
        if (i + 2 + l > n) return;
        if (p[i] == 12 && l) copia_txt(a->nome, sizeof a->nome, p + i + 2, l);
        i += 2 + l;
    }
}

static void le_dcp(ativo_t *a, const uint8_t *p, size_t n)
{
    /* FrameID 0xFEFF = resposta do Identify; cabeçalho DCP de 10 bytes depois do FrameID */
    if (n < 12 || be16(p) != 0xFEFF) return;
    size_t fim = 12 + be16(p + 10);
    if (fim > n) fim = n;
    for (size_t i = 12; i + 4 <= fim;) {
        size_t l = be16(p + i + 2);
        if (i + 4 + l > fim) return;
        const uint8_t *v = p + i + 4;                     /* começa com 2 bytes de BlockInfo */
        if (p[i] == 2 && p[i + 1] == 2 && l > 2) copia_txt(a->pn, sizeof a->pn, v + 2, l - 2);
        if (p[i] == 1 && p[i + 1] == 2 && l >= 6) memcpy(&a->ip, v + 2, 4);
        i += 4 + l + (l & 1);
    }
}

static void analisa(const uint8_t *b, uint32_t n)
{
    if (n < 14 || (b[6] & 1)) return;                     /* origem multicast = inválida */
    uint16_t et = be16(b + 12);
    const uint8_t *p = b + 14;
    if (et == 0x8100 && n >= 18) { et = be16(b + 16); p = b + 18; }
    size_t r = n - (p - b);

    if (xSemaphoreTake(s_mx, ESPERA_MX) != pdTRUE) { s_perdidos++; return; }
    s_quadros++;
    s_bytes += n;
    if (b[0] & 1) { if (b[0] == 0xff) s_bcast++; else s_mcast++; }

    ativo_t *a = acha(b + 6);
    int pr = P_OUTRO;
    uint32_t ip = 0;
    if (et == 0x0806) {
        pr = P_ARP;
        if (r >= 28 && !memcmp(p + 8, b + 6, 6)) memcpy(&ip, p + 14, 4);
    } else if (et == 0x0800 && r >= 20) {
        pr = P_IP4;
        size_t ihl = (p[0] & 15) * 4;
        memcpy(&ip, p + 12, 4);
        if (p[9] == 17 && ihl >= 20 && r >= ihl + 8) {
            uint16_t sp = be16(p + ihl), dp = be16(p + ihl + 2);
            if (sp == 68 && dp == 67) { pr = P_DHCP; if (a) le_dhcp(a, p + ihl + 8, r - ihl - 8); }
            else if (dp == 5353) pr = P_MDNS;
            else if (dp == 1900) pr = P_SSDP;
        }
    } else if (et == 0x86DD) {
        pr = P_IP6;
        if (r >= 48 && p[6] == 17 && be16(p + 42) == 5353) pr = P_MDNS;
    } else if (et == 0x8892) {
        pr = P_PN;
        if (a) le_dcp(a, p, r);
    } else if (et == 0x88CC) pr = P_LLDP;
    s_proto[pr]++;
    if (a) {
        a->quadros++;
        a->bytes += n;
        a->visto_us = esp_timer_get_time();
        a->protos |= 1u << pr;
        if (ip_local(ip)) a->ip = ip;                     /* IP roteado não é do MAC que o entregou */
    }
    xSemaphoreGive(s_mx);
}

static esp_err_t entrada(esp_eth_handle_t h, uint8_t *buf, uint32_t n, void *priv, void *info)
{
    analisa(buf, n);
    if (!(buf[0] & 1) && memcmp(buf, s_mac, 6)) { free(buf); return ESP_OK; }  /* só escuta */
    return esp_netif_receive((esp_netif_t *)priv, buf, n, NULL);
}

/* ---------- sondas ativas ---------- */
static void envia_arp(uint32_t alvo)
{
    uint8_t q[60] = {0};
    static const uint8_t cab[] = {0x08, 0x06, 0, 1, 8, 0, 6, 4, 0, 1};
    uint32_t ip = s_ip;
    memset(q, 0xff, 6);
    memcpy(q + 6, s_mac, 6);
    memcpy(q + 12, cab, sizeof cab);
    memcpy(q + 22, s_mac, 6);
    memcpy(q + 28, &ip, 4);
    memcpy(q + 38, &alvo, 4);
    esp_eth_transmit(s_eth, q, sizeof q);
}

static void envia_dcp(void)
{
    uint8_t q[60] = {0x01, 0x0e, 0xcf, 0, 0, 0};
    static const uint8_t dcp[] = {0x88, 0x92, 0xfe, 0xfe, 5, 0, 0, 0, 0, 1, 0, 0x80, 0, 4, 0xff, 0xff, 0, 0};
    memcpy(q + 6, s_mac, 6);
    memcpy(q + 12, dcp, sizeof dcp);
    esp_eth_transmit(s_eth, q, sizeof q);
}

static void t_sondas(void *x)
{
    /* 1ª varredura só 60 s depois de ligar: sobra tempo para um OTA mesmo se a varredura derrubar a rede */
    int64_t prox_arp = 60, prox_dcp = 60;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!s_ip) continue;
        int64_t t = esp_timer_get_time() / 1000000;
        if (t >= prox_arp || s_varrer) {
            s_varrer = false;
            prox_arp = t + CONFIG_COLETOR_VARRE_S;
            uint32_t m = ntohl(s_mask), rede = ntohl(s_ip) & m, hosts = ~m;
            if (hosts > 1023) hosts = 1023;               /* no máximo um /22 */
            for (uint32_t i = 1; i < hosts; i++) {
                if (rede + i != ntohl(s_ip)) envia_arp(htonl(rede + i));
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            s_varreduras++;
        }
        if (CONFIG_COLETOR_DCP_S && t >= prox_dcp) {
            prox_dcp = t + CONFIG_COLETOR_DCP_S;
            envia_dcp();
        }
    }
}

/* ---------- publicação ---------- */
typedef struct { char *b; size_t cap, n; } txt_t;
static void poe(txt_t *t, const char *f, ...)
{
    if (t->n >= t->cap) return;
    va_list v;
    va_start(v, f);
    int k = vsnprintf(t->b + t->n, t->cap - t->n, f, v);
    va_end(v);
    if (k > 0) t->n += k;
    if (t->n >= t->cap) t->n = t->cap - 1;
}

static void poe_ativo(txt_t *t, const ativo_t *a)
{
    const uint8_t *m = a->mac, *i = (const uint8_t *)&a->ip;
    poe(t, "{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"ip\":\"", m[0], m[1], m[2], m[3], m[4], m[5]);
    if (a->ip) poe(t, "%u.%u.%u.%u", i[0], i[1], i[2], i[3]);
    poe(t, "\",\"quadros\":%lu,\"bytes\":%llu,\"idade\":%lld,\"nome\":\"%s\",\"pn\":\"%s\",\"protos\":[",
        (unsigned long)a->quadros, (unsigned long long)a->bytes,
        (long long)((esp_timer_get_time() - a->visto_us) / 1000000), a->nome, a->pn);
    bool v = false;
    for (int k = 0; k < P_N; k++) if (a->protos >> k & 1) { poe(t, "%s\"%s\"", v ? "," : "", PNOME[k]); v = true; }
    poe(t, "]}");
}

static void pub(const char *topico, txt_t *t, int qos, int retem)
{
    esp_mqtt_client_publish(s_mqtt, topico, t->b, t->n, qos, retem);
}

static void pub_status(txt_t *t)
{
    const uint8_t *i = (const uint8_t *)&s_ip;
    t->n = 0;
    poe(t, "{\"online\":true,\"tipo\":\"esp32-p4\",\"fw\":\"%s\",\"ip\":\"%u.%u.%u.%u\",\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
        "\"uptime\":%lld,\"heap\":%lu,\"psram\":%lu,\"ativos\":%d,\"varreduras\":%lu,\"perdidos\":%lu}",
        esp_app_get_description()->version, i[0], i[1], i[2], i[3],
        s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5], (long long)(esp_timer_get_time() / 1000000),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        s_n, (unsigned long)s_varreduras, (unsigned long)s_perdidos);
    pub(BASE "/status", t, 1, 1);
}

/* Sem broker por 10 min: reinicia (rede travada não se recupera sozinha). Não interrompe OTA em curso. */
#define SEM_BROKER_US (600LL * 1000000)
static volatile bool s_em_ota;
static void vigia_broker(void)
{
    static int64_t ok_us;
    int64_t t = esp_timer_get_time();
    if (s_mqtt_ok || s_em_ota) ok_us = t;
    else if (t - ok_us > SEM_BROKER_US) { ESP_LOGE(TAG, "sem broker ha 10 min, reiniciando"); esp_restart(); }
}

static void t_publica(void *x)
{
    txt_t t = {.cap = 12288};
    t.b = heap_caps_malloc(t.cap, MALLOC_CAP_SPIRAM);
    assert(t.b);
    uint32_t q0 = 0, p0[P_N] = {0}, bc0 = 0, mc0 = 0, seg = 0;
    uint64_t b0 = 0;
    int64_t ant = esp_timer_get_time();
    TickType_t tk = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&tk, pdMS_TO_TICKS(1000));
        seg++;
        vigia_broker();
        int64_t ag = esp_timer_get_time();
        double dt = (ag - ant) / 1e6;
        ant = ag;

        xSemaphoreTake(s_mx, portMAX_DELAY);
        uint32_t q = s_quadros, bc = s_bcast, mc = s_mcast, p[P_N];
        uint64_t by = s_bytes;
        memcpy(p, s_proto, sizeof p);
        xSemaphoreGive(s_mx);
        if (s_mqtt_ok) {
            t.n = 0;
            poe(&t, "{\"qps\":%.1f,\"bps\":%.0f,\"bcast\":%lu,\"mcast\":%lu,\"total\":%lu,\"protos\":{",
                (q - q0) / dt, (by - b0) * 8 / dt, (unsigned long)(bc - bc0), (unsigned long)(mc - mc0), (unsigned long)q);
            for (int k = 0; k < P_N; k++) poe(&t, "%s\"%s\":%lu", k ? "," : "", PNOME[k], (unsigned long)(p[k] - p0[k]));
            poe(&t, "}}");
            pub(BASE "/trafego", &t, 0, 0);
        }
        q0 = q; b0 = by; bc0 = bc; mc0 = mc;
        memcpy(p0, p, sizeof p);
        if (!s_mqtt_ok) continue;                         /* s_novos fica na fila até o broker voltar */

        int idx;
        while (xQueuePeek(s_novos, &idx, 0) == pdTRUE) {
            t.n = 0;
            xSemaphoreTake(s_mx, portMAX_DELAY);
            poe_ativo(&t, &s_at[idx]);
            xSemaphoreGive(s_mx);
            pub(BASE "/novo", &t, 1, 0);
            xQueueReceive(s_novos, &idx, 0);
        }
        if (seg % CONFIG_COLETOR_PUBLICA_S == 1) {
            pub_status(&t);
            int tot = s_n, partes = (tot + POR_MSG - 1) / POR_MSG;
            for (int k = 0; k < partes; k++) {
                t.n = 0;
                poe(&t, "{\"parte\":%d,\"partes\":%d,\"ativos\":[", k + 1, partes);
                xSemaphoreTake(s_mx, portMAX_DELAY);
                for (int j = k * POR_MSG; j < tot && j < (k + 1) * POR_MSG; j++) {
                    if (j % POR_MSG) poe(&t, ",");
                    poe_ativo(&t, &s_at[j]);
                }
                xSemaphoreGive(s_mx);
                poe(&t, "]}");
                pub(BASE "/ativos", &t, 0, 0);
            }
        }
    }
}

static void ev_mqtt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    if (id == MQTT_EVENT_CONNECTED) {
        s_mqtt_ok = true;
        esp_mqtt_client_subscribe(s_mqtt, BASE "/cmd", 1);
        ESP_LOGI(TAG, "MQTT conectado");
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        s_mqtt_ok = false;
        ESP_LOGW(TAG, "MQTT desconectado");
    } else if (id == MQTT_EVENT_DATA) {
        if (e->data_len == 6 && !memcmp(e->data, "varrer", 6)) s_varrer = true;  /* único comando aceito */
    }
}

/* ---------- atualização pela rede ---------- */
static void t_reinicia(void *x) { vTaskDelay(pdMS_TO_TICKS(1000)); esp_restart(); }

static esp_err_t recebe_ota(httpd_req_t *r)
{
    char tk[80] = "";
    httpd_req_get_hdr_value_str(r, "X-Token", tk, sizeof tk);
    const char *ok = CONFIG_COLETOR_OTA_TOKEN;
    size_t n = strlen(ok);
    unsigned dif = strlen(tk) != n;
    for (size_t i = 0; i < n && i < sizeof tk; i++) dif |= tk[i] ^ ok[i];
    if (dif) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "token");

    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t h;
    esp_err_t e = dst ? esp_ota_begin(dst, OTA_WITH_SEQUENTIAL_WRITES, &h) : ESP_ERR_NOT_FOUND;
    char m[96];
    if (e != ESP_OK) {
        snprintf(m, sizeof m, "ota_begin: %s", esp_err_to_name(e));
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, m);
    }
    char *b = malloc(4096);
    int falta = r->content_len, k = 0, espera = 0;
    bool bom = b != NULL && falta > 0;
    while (bom && falta > 0) {
        k = httpd_req_recv(r, b, falta < 4096 ? falta : 4096);
        if (k == HTTPD_SOCK_ERR_TIMEOUT && ++espera < 5) continue;
        bom = k > 0 && (e = esp_ota_write(h, b, k)) == ESP_OK;
        falta -= k > 0 ? k : 0;
    }
    free(b);
    if (!bom) {
        esp_ota_abort(h);
        snprintf(m, sizeof m, "gravacao: %s, recv=%d, faltam=%d", esp_err_to_name(e), k, falta);
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, m);
    }
    if (esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(dst) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "imagem invalida");
    httpd_resp_sendstr(r, "ok, reiniciando\n");
    xTaskCreate(t_reinicia, "reinicia", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t h_ota(httpd_req_t *r)
{
    s_em_ota = true;
    esp_err_t e = recebe_ota(r);
    s_em_ota = false;
    return e;
}

static void inicia_ota(void)
{
    if (!strlen(CONFIG_COLETOR_OTA_TOKEN)) return;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 8192;
    httpd_handle_t s;
    static const httpd_uri_t u = {.uri = "/ota", .method = HTTP_POST, .handler = h_ota};
    if (httpd_start(&s, &c) == ESP_OK) httpd_register_uri_handler(s, &u);
}

#if CONFIG_COLETOR_AUTOTESTE
#include "esp_image_format.h"
#include "lwip/sockets.h"
/* Bancada, sem rede: POST /ota para 127.0.0.1 com a própria imagem. Sem IP, a imagem nova deve voltar sozinha. */
static void t_autoteste(void *x)
{
    const esp_partition_t *eu = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    esp_err_t e = esp_ota_get_state_partition(eu, &st);
    printf("AUTOTESTE rodando=%s estado=%d (%s) v%s\n", eu->label, (int)st, esp_err_to_name(e), esp_app_get_description()->version);
    if (st == ESP_OTA_IMG_PENDING_VERIFY) {
        printf("AUTOTESTE 1/2 OK: imagem recebida por OTA iniciou; aguardando a volta automatica (90 s)\n");
        vTaskDelete(NULL);
    }
    if (esp_ota_get_last_invalid_partition()) {
        printf("AUTOTESTE 2/2 OK: sem IP, voltou sozinha para %s\nAUTOTESTE FIM\n", eu->label);
        vTaskDelete(NULL);
    }
    vTaskDelay(pdMS_TO_TICKS(3000));
    esp_partition_pos_t pos = {.offset = eu->address, .size = eu->size};
    esp_image_metadata_t im = {0};
    e = esp_image_get_metadata(&pos, &im);
    uint8_t *b = malloc(4096);
    struct sockaddr_in d = {.sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (e != ESP_OK || !b || s < 0 || connect(s, (struct sockaddr *)&d, sizeof d)) {
        printf("AUTOTESTE FALHOU antes do envio: imagem=%s sock=%d errno=%d\n", esp_err_to_name(e), s, errno);
        vTaskDelete(NULL);
    }
    int n = snprintf((char *)b, 4096, "POST /ota HTTP/1.1\r\nHost: p4\r\nX-Token: %s\r\nContent-Length: %lu\r\n\r\n",
                     CONFIG_COLETOR_OTA_TOKEN, (unsigned long)im.image_len);
    bool ok = send(s, b, n, 0) == n;
    uint32_t o = 0;
    int64_t t0 = esp_timer_get_time();
    while (ok && o < im.image_len) {
        uint32_t k = im.image_len - o < 4096 ? im.image_len - o : 4096;
        ok = esp_partition_read(eu, o, b, k) == ESP_OK;
        for (uint32_t j = 0; ok && j < k;) { int w = send(s, b + j, k - j, 0); if (w <= 0) ok = false; else j += w; }
        if (ok) o += k;
    }
    printf("AUTOTESTE enviou %lu de %lu bytes em %lld ms\n", (unsigned long)o, (unsigned long)im.image_len,
           (long long)((esp_timer_get_time() - t0) / 1000));
    n = recv(s, b, 4095, 0);
    b[n > 0 ? n : 0] = 0;
    printf("AUTOTESTE resposta: %s\n", n > 0 ? (char *)b : "(nenhuma)");
    if (n <= 0 || !strstr((char *)b, " 200 ")) printf("AUTOTESTE FALHOU\n");
    vTaskDelete(NULL);
}
#endif

/* Imagem nova que não pega IP em 90 s volta para a anterior. */
static void t_confirma(void *x)
{
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        for (int i = 0; i < 90 && !s_ip; i++) vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_ip) esp_ota_mark_app_invalid_rollback_and_reboot();
        vTaskDelay(pdMS_TO_TICKS(15000));                 /* e precisa ficar 15 s de pé */
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "imagem nova confirmada");
    }
    vTaskDelete(NULL);
}

/* ---------- rede ---------- */
static void ev_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    static bool ligado;
    if (id != IP_EVENT_ETH_GOT_IP) { if (id == IP_EVENT_ETH_LOST_IP) s_ip = 0; return; }
    const esp_netif_ip_info_t *i = &((ip_event_got_ip_t *)data)->ip_info;
    s_mask = i->netmask.addr;
    s_ip = i->ip.addr;
    ESP_LOGI(TAG, "IP " IPSTR, IP2STR(&i->ip));
    if (!ligado) { ligado = true; esp_mqtt_client_start(s_mqtt); inicia_ota(); }
}

static void inicia_eth(void)
{
    eth_mac_config_t mc = ETH_MAC_DEFAULT_CONFIG();
    mc.rx_task_stack_size = 6144;
    eth_phy_config_t pc = ETH_PHY_DEFAULT_CONFIG();
    pc.phy_addr = ESP_ETH_PHY_ADDR_AUTO;
    pc.reset_gpio_num = CONFIG_COLETOR_PHY_RST;
    eth_esp32_emac_config_t ec = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    ec.smi_gpio.mdc_num = CONFIG_COLETOR_MDC;
    ec.smi_gpio.mdio_num = CONFIG_COLETOR_MDIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&ec, &mc);
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&pc);
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&cfg, &s_eth));
    ESP_ERROR_CHECK(esp_eth_ioctl(s_eth, ETH_CMD_G_MAC_ADDR, s_mac));

    esp_netif_config_t nc = ESP_NETIF_DEFAULT_ETH();
    s_netif = esp_netif_new(&nc);
    ESP_ERROR_CHECK(esp_netif_attach(s_netif, esp_eth_new_netif_glue(s_eth)));
    /* troca a entrada padrão pela nossa: analisa e depois entrega à pilha TCP/IP */
    ESP_ERROR_CHECK(esp_eth_update_input_path_info(s_eth, entrada, s_netif));
    bool sim = true;
    ESP_ERROR_CHECK(esp_eth_ioctl(s_eth, ETH_CMD_S_PROMISCUOUS, &sim));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, ev_ip, NULL));
    ESP_ERROR_CHECK(esp_eth_start(s_eth));
}

void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
    s_mx = xSemaphoreCreateMutex();
    s_novos = xQueueCreate(MAX_ATIVOS, sizeof(int));
    s_at = heap_caps_calloc(MAX_ATIVOS, sizeof *s_at, MALLOC_CAP_SPIRAM);
    assert(s_mx && s_novos && s_at);
    memset(s_hash, 0xff, sizeof s_hash);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    const esp_mqtt_client_config_t m = {
        .broker.address.uri = CONFIG_COLETOR_MQTT_URI,
        .session.last_will = {.topic = BASE "/status", .msg = "{\"online\":false}", .qos = 1, .retain = 1},
        .session.keepalive = 15,
        .buffer.size = 2048,
        .buffer.out_size = 4096,
    };
    s_mqtt = esp_mqtt_client_init(&m);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, ev_mqtt, NULL));

    xTaskCreate(t_confirma, "confirma", 4096, NULL, 3, NULL);
    inicia_eth();
    xTaskCreate(t_publica, "publica", 8192, NULL, 5, NULL);
    xTaskCreate(t_sondas, "sondas", 4096, NULL, 4, NULL);
#if CONFIG_COLETOR_AUTOTESTE
    inicia_ota();
    xTaskCreate(t_autoteste, "autoteste", 6144, NULL, 4, NULL);
#endif
}
