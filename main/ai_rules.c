#include "ai_rules.h"
#include "app_settings.h"
#include "deye_data.h"
#include "tuya_devices.h"
#include "ac_control.h"
#include "telegram_notify.h"
#include "wifi_manager.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "ai_rules";
#define AI_RULES_PATH "/spiffs/ai_rules.json"
#define MAX_AI_RULES 24

typedef struct {
    char id[28];
    char text[160];
    bool enabled;
    char source[16];      // plug | sensor | dehum | ac | inverter
    char target_name[48];
    char metric[32];
    char op[4];           // > >= < <= == !=
    double threshold;
    char start_hhmm[8];
    char end_hhmm[8];
    int min_minutes;
    int cooldown_min;
    char created_at[20];
    char last_triggered_at[20];
    int64_t last_triggered_ts;
    int64_t cond_since_ts;
    bool has_action;
    char action_target_type[12];
    char action_target_name[48];
    char action_cmd_json[192];
} ai_rule_t;

static ai_rule_t s_rules[MAX_AI_RULES];
static int s_rule_count = 0;
static SemaphoreHandle_t s_rules_mutex = NULL;

static void format_now_str(char *out, size_t out_sz)
{
    time_t now = time(NULL);
    struct tm tmi;
    localtime_r(&now, &tmi);
    if (tmi.tm_year + 1900 >= 2024) {
        snprintf(out, out_sz, "%04d-%02d-%02d %02d:%02d",
                 tmi.tm_year + 1900, tmi.tm_mon + 1, tmi.tm_mday,
                 tmi.tm_hour, tmi.tm_min);
    } else {
        snprintf(out, out_sz, "--");
    }
}

static void save_rules_locked(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return;
    for (int i = 0; i < s_rule_count; i++) {
        const ai_rule_t *r = &s_rules[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", r->id);
        cJSON_AddStringToObject(o, "text", r->text);
        cJSON_AddBoolToObject(o, "enabled", r->enabled);
        cJSON_AddStringToObject(o, "source", r->source);
        cJSON_AddStringToObject(o, "target_name", r->target_name);
        cJSON_AddStringToObject(o, "metric", r->metric);
        cJSON_AddStringToObject(o, "op", r->op);
        cJSON_AddNumberToObject(o, "threshold", r->threshold);
        cJSON_AddStringToObject(o, "start_hhmm", r->start_hhmm);
        cJSON_AddStringToObject(o, "end_hhmm", r->end_hhmm);
        cJSON_AddNumberToObject(o, "min_minutes", r->min_minutes);
        cJSON_AddNumberToObject(o, "cooldown_min", r->cooldown_min);
        cJSON_AddStringToObject(o, "created_at", r->created_at);
        cJSON_AddStringToObject(o, "last_triggered_at", r->last_triggered_at);
        cJSON_AddNumberToObject(o, "last_triggered_ts", (double)r->last_triggered_ts);
        if (r->has_action && r->action_target_type[0]) {
            cJSON *act = cJSON_CreateObject();
            cJSON_AddStringToObject(act, "type", "device_control");
            cJSON_AddStringToObject(act, "target_type", r->action_target_type);
            cJSON_AddStringToObject(act, "target_name", r->action_target_name);
            cJSON *cmd_obj = r->action_cmd_json[0] ? cJSON_Parse(r->action_cmd_json) : NULL;
            if (cmd_obj) cJSON_AddItemToObject(act, "command", cmd_obj);
            cJSON_AddItemToObject(o, "action", act);
        }
        cJSON_AddItemToArray(arr, o);
    }
    char *js = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!js) return;
    FILE *f = fopen(AI_RULES_PATH, "w");
    if (f) {
        fwrite(js, 1, strlen(js), f);
        fclose(f);
    }
    free(js);
}

static void load_rules_locked(void)
{
    s_rule_count = 0;
    FILE *f = fopen(AI_RULES_PATH, "r");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 32768) {
        fclose(f);
        return;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';

    cJSON *arr = cJSON_Parse(buf);
    free(buf);
    if (!cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        return;
    }

    cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (s_rule_count >= MAX_AI_RULES) break;
        if (!cJSON_IsObject(item)) continue;
        ai_rule_t *r = &s_rules[s_rule_count];
        memset(r, 0, sizeof(*r));
        cJSON *v;
        if ((v = cJSON_GetObjectItem(item, "id")) && cJSON_IsString(v)) snprintf(r->id, sizeof(r->id), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "text")) && cJSON_IsString(v)) snprintf(r->text, sizeof(r->text), "%s", v->valuestring);
        r->enabled = !(v = cJSON_GetObjectItem(item, "enabled")) || !cJSON_IsFalse(v);
        if ((v = cJSON_GetObjectItem(item, "source")) && cJSON_IsString(v)) snprintf(r->source, sizeof(r->source), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "target_name")) && cJSON_IsString(v)) snprintf(r->target_name, sizeof(r->target_name), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "metric")) && cJSON_IsString(v)) snprintf(r->metric, sizeof(r->metric), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "op")) && cJSON_IsString(v)) snprintf(r->op, sizeof(r->op), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "threshold")) && cJSON_IsNumber(v)) r->threshold = v->valuedouble;
        if ((v = cJSON_GetObjectItem(item, "start_hhmm")) && cJSON_IsString(v)) snprintf(r->start_hhmm, sizeof(r->start_hhmm), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "end_hhmm")) && cJSON_IsString(v)) snprintf(r->end_hhmm, sizeof(r->end_hhmm), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "min_minutes")) && cJSON_IsNumber(v)) r->min_minutes = v->valueint;
        r->cooldown_min = ((v = cJSON_GetObjectItem(item, "cooldown_min")) && cJSON_IsNumber(v) && v->valueint >= 1) ? v->valueint : 30;
        if ((v = cJSON_GetObjectItem(item, "created_at")) && cJSON_IsString(v)) snprintf(r->created_at, sizeof(r->created_at), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "last_triggered_at")) && cJSON_IsString(v)) snprintf(r->last_triggered_at, sizeof(r->last_triggered_at), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItem(item, "last_triggered_ts")) && cJSON_IsNumber(v)) r->last_triggered_ts = (int64_t)v->valuedouble;
        cJSON *act = cJSON_GetObjectItem(item, "action");
        if (cJSON_IsObject(act)) {
            const char *at = cJSON_GetStringValue(cJSON_GetObjectItem(act, "type"));
            const char *tt = cJSON_GetStringValue(cJSON_GetObjectItem(act, "target_type"));
            const char *tn = cJSON_GetStringValue(cJSON_GetObjectItem(act, "target_name"));
            cJSON *cmd = cJSON_GetObjectItem(act, "command");
            if ((!at || strcmp(at, "device_control") == 0) && tt && tt[0] && cJSON_IsObject(cmd)) {
                r->has_action = true;
                snprintf(r->action_target_type, sizeof(r->action_target_type), "%s", tt);
                if (tn) snprintf(r->action_target_name, sizeof(r->action_target_name), "%s", tn);
                char *cjs = cJSON_PrintUnformatted(cmd);
                if (cjs) {
                    snprintf(r->action_cmd_json, sizeof(r->action_cmd_json), "%s", cjs);
                    free(cjs);
                }
            }
        }
        s_rule_count++;
    }
    cJSON_Delete(arr);
    ESP_LOGI(TAG, "Loaded %d AI rules from SPIFFS", s_rule_count);
}

void ai_rules_get_json(char *out_json, size_t out_sz)
{
    if (!out_json || out_sz == 0) return;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_CreateArray();
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        for (int i = 0; i < s_rule_count; i++) {
            const ai_rule_t *r = &s_rules[i];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "index", i + 1);
            cJSON_AddStringToObject(o, "id", r->id);
            cJSON_AddStringToObject(o, "text", r->text);
            cJSON_AddBoolToObject(o, "enabled", r->enabled);
            cJSON_AddStringToObject(o, "source", r->source);
            cJSON_AddStringToObject(o, "target_name", r->target_name);
            cJSON_AddStringToObject(o, "metric", r->metric);
            cJSON_AddStringToObject(o, "op", r->op);
            cJSON_AddNumberToObject(o, "threshold", r->threshold);
            cJSON_AddStringToObject(o, "start_hhmm", r->start_hhmm);
            cJSON_AddStringToObject(o, "end_hhmm", r->end_hhmm);
            cJSON_AddNumberToObject(o, "min_minutes", r->min_minutes);
            cJSON_AddNumberToObject(o, "cooldown_min", r->cooldown_min);
            cJSON_AddStringToObject(o, "created_at", r->created_at);
            cJSON_AddStringToObject(o, "last_triggered_at", r->last_triggered_at);
            if (r->has_action && r->action_target_type[0]) {
                cJSON *act = cJSON_CreateObject();
                cJSON_AddStringToObject(act, "type", "device_control");
                cJSON_AddStringToObject(act, "target_type", r->action_target_type);
                cJSON_AddStringToObject(act, "target_name", r->action_target_name);
                cJSON *cmd_obj = r->action_cmd_json[0] ? cJSON_Parse(r->action_cmd_json) : NULL;
                if (cmd_obj) cJSON_AddItemToObject(act, "command", cmd_obj);
                cJSON_AddItemToObject(o, "action", act);
            }
            cJSON_AddItemToArray(arr, o);
        }
        xSemaphoreGive(s_rules_mutex);
    }
    cJSON_AddItemToObject(root, "rules", arr);
    char *js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (js) {
        snprintf(out_json, out_sz, "%s", js);
        free(js);
    } else {
        snprintf(out_json, out_sz, "{\"ok\":true,\"rules\":[]}");
    }
}

bool ai_rules_add_from_json(const cJSON *rule_obj, int *out_index)
{
    if (!cJSON_IsObject(rule_obj) || !s_rules_mutex) return false;
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    if (s_rule_count >= MAX_AI_RULES) {
        xSemaphoreGive(s_rules_mutex);
        return false;
    }

    ai_rule_t *r = &s_rules[s_rule_count];
    memset(r, 0, sizeof(*r));
    snprintf(r->id, sizeof(r->id), "r_%lld_%d", (long long)(esp_timer_get_time() / 1000LL), s_rule_count + 1);
    cJSON *v;
    v = cJSON_GetObjectItem(rule_obj, "text");
    snprintf(r->text, sizeof(r->text), "%s", (cJSON_IsString(v) && v->valuestring[0]) ? v->valuestring : "Regula Argus AI");
    r->enabled = true;

    v = cJSON_GetObjectItem(rule_obj, "source");
    const char *src = (cJSON_IsString(v) && v->valuestring[0]) ? v->valuestring : "inverter";
    if (strcmp(src, "plug") == 0 || strcmp(src, "sensor") == 0 || strcmp(src, "dehum") == 0 ||
        strcmp(src, "ac") == 0 || strcmp(src, "inverter") == 0) {
        snprintf(r->source, sizeof(r->source), "%s", src);
    } else {
        snprintf(r->source, sizeof(r->source), "inverter");
    }

    v = cJSON_GetObjectItem(rule_obj, "target_name");
    if (cJSON_IsString(v)) snprintf(r->target_name, sizeof(r->target_name), "%s", v->valuestring);

    v = cJSON_GetObjectItem(rule_obj, "metric");
    if (cJSON_IsString(v)) snprintf(r->metric, sizeof(r->metric), "%s", v->valuestring);

    v = cJSON_GetObjectItem(rule_obj, "op");
    const char *op = (cJSON_IsString(v) && v->valuestring[0]) ? v->valuestring : ">";
    if (strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 || strcmp(op, "<") == 0 ||
        strcmp(op, "<=") == 0 || strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) {
        snprintf(r->op, sizeof(r->op), "%s", op);
    } else {
        snprintf(r->op, sizeof(r->op), ">");
    }

    v = cJSON_GetObjectItem(rule_obj, "threshold");
    r->threshold = cJSON_IsNumber(v) ? v->valuedouble : 0.0;

    v = cJSON_GetObjectItem(rule_obj, "start_hhmm");
    if (cJSON_IsString(v)) snprintf(r->start_hhmm, sizeof(r->start_hhmm), "%s", v->valuestring);
    v = cJSON_GetObjectItem(rule_obj, "end_hhmm");
    if (cJSON_IsString(v)) snprintf(r->end_hhmm, sizeof(r->end_hhmm), "%s", v->valuestring);

    v = cJSON_GetObjectItem(rule_obj, "min_minutes");
    r->min_minutes = (cJSON_IsNumber(v) && v->valueint > 0) ? v->valueint : 0;

    v = cJSON_GetObjectItem(rule_obj, "cooldown_min");
    r->cooldown_min = (cJSON_IsNumber(v) && v->valueint >= 1) ? v->valueint : 30;

    cJSON *act = cJSON_GetObjectItem(rule_obj, "action");
    if (cJSON_IsObject(act)) {
        const char *at = cJSON_GetStringValue(cJSON_GetObjectItem(act, "type"));
        const char *tt = cJSON_GetStringValue(cJSON_GetObjectItem(act, "target_type"));
        const char *tn = cJSON_GetStringValue(cJSON_GetObjectItem(act, "target_name"));
        cJSON *cmd = cJSON_GetObjectItem(act, "command");
        if ((!at || strcmp(at, "device_control") == 0) && tt &&
            (strcmp(tt, "ac") == 0 || strcmp(tt, "plug") == 0 || strcmp(tt, "dehum") == 0) &&
            cJSON_IsObject(cmd)) {
            r->has_action = true;
            snprintf(r->action_target_type, sizeof(r->action_target_type), "%s", tt);
            if (tn) snprintf(r->action_target_name, sizeof(r->action_target_name), "%s", tn);
            char *cjs = cJSON_PrintUnformatted(cmd);
            if (cjs) {
                snprintf(r->action_cmd_json, sizeof(r->action_cmd_json), "%s", cjs);
                free(cjs);
            }
        }
    }

    format_now_str(r->created_at, sizeof(r->created_at));
    s_rule_count++;
    if (out_index) *out_index = s_rule_count;
    save_rules_locked();
    xSemaphoreGive(s_rules_mutex);
    return true;
}

bool ai_rules_delete(int index_1based)
{
    if (!s_rules_mutex) return false;
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    int idx = index_1based - 1;
    if (idx < 0 || idx >= s_rule_count) {
        xSemaphoreGive(s_rules_mutex);
        return false;
    }
    for (int i = idx; i + 1 < s_rule_count; i++) {
        s_rules[i] = s_rules[i + 1];
    }
    s_rule_count--;
    save_rules_locked();
    xSemaphoreGive(s_rules_mutex);
    return true;
}

bool ai_rules_toggle(int index_1based, int force_state)
{
    if (!s_rules_mutex) return false;
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    int idx = index_1based - 1;
    if (idx < 0 || idx >= s_rule_count) {
        xSemaphoreGive(s_rules_mutex);
        return false;
    }
    s_rules[idx].enabled = (force_state < 0) ? !s_rules[idx].enabled : (force_state != 0);
    s_rules[idx].cond_since_ts = 0;
    save_rules_locked();
    xSemaphoreGive(s_rules_mutex);
    return true;
}

bool ai_rules_clear_all(void)
{
    if (!s_rules_mutex) return false;
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    s_rule_count = 0;
    save_rules_locked();
    xSemaphoreGive(s_rules_mutex);
    return true;
}

void ai_rules_format_context(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!s_rules_mutex || xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(300)) != pdTRUE) {
        snprintf(out, out_sz, "Reguli Argus salvate: 0\n");
        return;
    }
    size_t pos = (size_t)snprintf(out, out_sz, "Reguli Argus salvate (%d):\n", s_rule_count);
    for (int i = 0; i < s_rule_count && pos + 64 < out_sz; i++) {
        const ai_rule_t *r = &s_rules[i];
        const char *iv = (r->start_hhmm[0] && r->end_hhmm[0]) ? r->start_hhmm : "Non-stop";
        pos += (size_t)snprintf(out + pos, out_sz - pos,
                                "#%d [%s] %s (%s %s %s %.1f, interval %s%s%s%s%s, ultima alerta: %s)\n",
                                i + 1, r->enabled ? "ON" : "OFF", r->text,
                                r->target_name[0] ? r->target_name : r->source,
                                r->metric, r->op, r->threshold,
                                iv, (r->start_hhmm[0] && r->end_hhmm[0]) ? "-" : "",
                                (r->start_hhmm[0] && r->end_hhmm[0]) ? r->end_hhmm : "",
                                r->has_action ? ", actiune=" : "",
                                r->has_action ? r->action_target_type : "",
                                r->last_triggered_at[0] ? r->last_triggered_at : "niciodata");
    }
    xSemaphoreGive(s_rules_mutex);
}

static void strip_tag_block(char *reply, const char *open_tag, const char *close_tag,
                            void (*on_json)(const cJSON *, bool *), bool *changed)
{
    char *s = strstr(reply, open_tag);
    if (!s) return;
    char *e = close_tag ? strstr(s + strlen(open_tag), close_tag) : NULL;
    if (close_tag && !e) return;

    if (on_json && close_tag) {
        size_t jlen = (size_t)(e - (s + strlen(open_tag)));
        char *jbuf = malloc(jlen + 1);
        if (jbuf) {
            memcpy(jbuf, s + strlen(open_tag), jlen);
            jbuf[jlen] = '\0';
            cJSON *j = cJSON_Parse(jbuf);
            if (j) {
                on_json(j, changed);
                cJSON_Delete(j);
            }
            free(jbuf);
        }
    }

    char *after = close_tag ? (e + strlen(close_tag)) : (s + strlen(open_tag));
    memmove(s, after, strlen(after) + 1);
}

static void on_add_rule_cb(const cJSON *j, bool *changed)
{
    if (ai_rules_add_from_json(j, NULL) && changed) *changed = true;
}

static void on_del_rule_cb(const cJSON *j, bool *changed)
{
    cJSON *ix = cJSON_GetObjectItem(j, "index");
    if (cJSON_IsNumber(ix) && ai_rules_delete(ix->valueint) && changed) *changed = true;
}

static void on_toggle_rule_cb(const cJSON *j, bool *changed)
{
    cJSON *ix = cJSON_GetObjectItem(j, "index");
    cJSON *en = cJSON_GetObjectItem(j, "enabled");
    int st = cJSON_IsBool(en) ? (cJSON_IsTrue(en) ? 1 : 0) : -1;
    if (cJSON_IsNumber(ix) && ai_rules_toggle(ix->valueint, st) && changed) *changed = true;
}

static bool ai_exec_device_action(const char *target_type, const char *target_name,
                                  const cJSON *cmd_obj, char *err_buf, size_t err_sz)
{
    if (err_buf && err_sz > 0) err_buf[0] = '\0';
    if (!target_type || !target_type[0] || !cJSON_IsObject(cmd_obj)) {
        if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "Comanda invalida.");
        return false;
    }

    if (strcmp(target_type, "ac") == 0) {
        ac_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cJSON *p = cJSON_GetObjectItem(cmd_obj, "power");
        if (cJSON_IsBool(p)) {
            cmd.has_power = true;
            cmd.power = cJSON_IsTrue(p);
        }
        cJSON *tt = cJSON_GetObjectItem(cmd_obj, "target_temp");
        if (cJSON_IsNumber(tt)) {
            cmd.has_target_temp = true;
            cmd.target_temp = tt->valueint;
        }
        cJSON *md = cJSON_GetObjectItem(cmd_obj, "mode");
        if (cJSON_IsString(md) && md->valuestring[0]) {
            cmd.has_mode = true;
            snprintf(cmd.mode, sizeof(cmd.mode), "%s", md->valuestring);
        }
        cJSON *fs = cJSON_GetObjectItem(cmd_obj, "fan_speed");
        if (cJSON_IsNumber(fs)) {
            cmd.has_fan_speed = true;
            cmd.fan_speed = fs->valueint;
        }
        ac_state_t st;
        memset(&st, 0, sizeof(st));
        return ac_control_send_cmd(&cmd, &st, err_buf, err_sz);
    }

    if (strcmp(target_type, "plug") == 0 || strcmp(target_type, "dehum") == 0) {
        tuya_dev_kind_t kind = (strcmp(target_type, "dehum") == 0) ? TUYA_KIND_DEHUM : TUYA_KIND_PLUG;
        char did[48] = {0};
        if (!tuya_dev_find_id_by_name(kind, target_name, did, sizeof(did))) {
            if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "Dispozitiv %s negasit.", target_type);
            return false;
        }
        cJSON *req = cJSON_Duplicate(cmd_obj, true);
        if (!req) {
            if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "Memorie insuficienta.");
            return false;
        }
        cJSON_DeleteItemFromObject(req, "device_id");
        cJSON_AddStringToObject(req, "device_id", did);
        char *req_str = cJSON_PrintUnformatted(req);
        cJSON_Delete(req);
        if (!req_str) return false;
        char *res_str = tuya_dev_control_json(kind, req_str);
        free(req_str);
        if (!res_str) return false;
        cJSON *res_j = cJSON_Parse(res_str);
        free(res_str);
        bool ok = false;
        if (res_j) {
            ok = cJSON_IsTrue(cJSON_GetObjectItem(res_j, "ok"));
            if (!ok && err_buf && err_sz > 0) {
                const char *e = cJSON_GetStringValue(cJSON_GetObjectItem(res_j, "error"));
                snprintf(err_buf, err_sz, "%s", e ? e : "Eroare control dispozitiv.");
            }
            cJSON_Delete(res_j);
        }
        return ok;
    }

    if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "Tip dispozitiv necunoscut.");
    return false;
}

static char s_exec_err_msg[128] = {0};

static void on_exec_device_cb(const cJSON *j, bool *changed)
{
    (void)changed;
    const char *tt = cJSON_GetStringValue(cJSON_GetObjectItem(j, "target_type"));
    const char *tn = cJSON_GetStringValue(cJSON_GetObjectItem(j, "target_name"));
    cJSON *cmd = cJSON_GetObjectItem(j, "command");
    char err[128] = {0};
    if (!ai_exec_device_action(tt, tn, cmd, err, sizeof(err))) {
        snprintf(s_exec_err_msg, sizeof(s_exec_err_msg), "%s", err[0] ? err : "Eroare executie comanda.");
        ESP_LOGW(TAG, "EXEC_DEVICE failed (%s/%s): %s", tt ? tt : "", tn ? tn : "", s_exec_err_msg);
    } else {
        ESP_LOGI(TAG, "EXEC_DEVICE ok (%s/%s)", tt ? tt : "", tn ? tn : "");
    }
}

void ai_rules_process_ai_tags(char *reply, bool *out_changed)
{
    if (out_changed) *out_changed = false;
    if (!reply) return;
    s_exec_err_msg[0] = '\0';

    strip_tag_block(reply, "[ADD_RULE]", "[/ADD_RULE]", on_add_rule_cb, out_changed);
    strip_tag_block(reply, "[DEL_RULE]", "[/DEL_RULE]", on_del_rule_cb, out_changed);
    strip_tag_block(reply, "[TOGGLE_RULE]", "[/TOGGLE_RULE]", on_toggle_rule_cb, out_changed);
    strip_tag_block(reply, "[EXEC_DEVICE]", "[/EXEC_DEVICE]", on_exec_device_cb, out_changed);
    if (strstr(reply, "[CLEAR_RULES]")) {
        if (ai_rules_clear_all() && out_changed) *out_changed = true;
        strip_tag_block(reply, "[CLEAR_RULES]", NULL, NULL, NULL);
    }

    size_t len = strlen(reply);
    while (len > 0 && (reply[len - 1] == '\n' || reply[len - 1] == '\r' || reply[len - 1] == ' ')) {
        reply[--len] = '\0';
    }
    if (s_exec_err_msg[0] && len < 2800) {
        snprintf(reply + len, 3072 - len, "\n\n\xE2\x9A\xA0\xEF\xB8\x8F Eroare comand\xC4\x83 dispozitiv: %s", s_exec_err_msg);
    }
}

static bool rule_in_window(const char *start_hhmm, const char *end_hhmm, const struct tm *tmi)
{
    if (!start_hhmm || !start_hhmm[0] || !end_hhmm || !end_hhmm[0]) return true;
    int sh = 0, sm = 0, eh = 0, em = 0;
    if (sscanf(start_hhmm, "%d:%d", &sh, &sm) != 2 || sscanf(end_hhmm, "%d:%d", &eh, &em) != 2) {
        return true;
    }
    int cur_m = tmi->tm_hour * 60 + tmi->tm_min;
    int st_m = sh * 60 + sm;
    int en_m = eh * 60 + em;
    if (st_m == en_m) return true;
    if (st_m < en_m) return (cur_m >= st_m && cur_m < en_m);
    return (cur_m >= st_m || cur_m < en_m);
}

static bool rule_compare(double val, const char *op, double thresh)
{
    if (strcmp(op, ">") == 0) return val > thresh;
    if (strcmp(op, ">=") == 0) return val >= thresh;
    if (strcmp(op, "<") == 0) return val < thresh;
    if (strcmp(op, "<=") == 0) return val <= thresh;
    if (strcmp(op, "==") == 0) return fabs(val - thresh) < 0.001;
    if (strcmp(op, "!=") == 0) return fabs(val - thresh) >= 0.001;
    return false;
}

static bool ci_contains_str(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl) == 0) return true;
    }
    return false;
}

static bool read_tuya_dev_metric(tuya_dev_kind_t kind, const char *target_name, const char *metric,
                                 double *out_val, char *out_label, size_t label_sz)
{
    char *js = tuya_dev_status_json(kind);
    if (!js) return false;
    cJSON *root = cJSON_Parse(js);
    free(js);
    if (!root) return false;

    bool found = false;
    cJSON *devs = cJSON_GetObjectItem(root, "devices");
    cJSON *sel_st = cJSON_GetObjectItem(root, "state");
    cJSON *picked_st = NULL;
    const char *picked_name = target_name && target_name[0] ? target_name : "Dispozitiv";

    if (cJSON_IsArray(devs)) {
        cJSON *d = NULL;
        cJSON_ArrayForEach(d, devs) {
            const char *nm = cJSON_GetStringValue(cJSON_GetObjectItem(d, "name"));
            if (!target_name || !target_name[0] || (nm && ci_contains_str(nm, target_name))) {
                if (nm) picked_name = nm;
                cJSON *dst = cJSON_GetObjectItem(d, "state");
                picked_st = cJSON_IsObject(dst) ? dst : sel_st;
                break;
            }
        }
    } else if (cJSON_IsObject(sel_st)) {
        picked_st = sel_st;
    }

    if (cJSON_IsObject(picked_st)) {
        cJSON *mv = cJSON_GetObjectItem(picked_st, metric);
        if (!mv && strcmp(metric, "temp") == 0) mv = cJSON_GetObjectItem(picked_st, "temp_c");
        if (!mv && strcmp(metric, "humidity") == 0) mv = cJSON_GetObjectItem(picked_st, "current_humidity");
        if (cJSON_IsNumber(mv)) {
            *out_val = mv->valuedouble;
            found = true;
        } else if (cJSON_IsBool(mv)) {
            *out_val = cJSON_IsTrue(mv) ? 1.0 : 0.0;
            found = true;
        }
        snprintf(out_label, label_sz, "%s", picked_name);
    }

    cJSON_Delete(root);
    return found;
}

static bool read_rule_metric(const ai_rule_t *r, double *out_val, char *out_label, size_t label_sz)
{
    if (strcmp(r->metric, "always") == 0) {
        snprintf(out_label, label_sz, "Program orar");
        *out_val = 1.0;
        return true;
    }
    if (strcmp(r->source, "inverter") == 0) {
        deye_data_t d;
        deye_data_get(&d);
        if (!d.logger_connected) return false;
        snprintf(out_label, label_sz, "Invertor Deye");
        if (strcmp(r->metric, "battery_soc") == 0) { *out_val = d.battery_soc; return true; }
        if (strcmp(r->metric, "pv_power_w") == 0) { *out_val = d.pv_power_w; return true; }
        if (strcmp(r->metric, "load_power_w") == 0) { *out_val = d.load_power_w; return true; }
        if (strcmp(r->metric, "grid_power_w") == 0) { *out_val = d.grid_power_w; return true; }
        if (strcmp(r->metric, "grid_volts") == 0) { *out_val = d.grid_volts; return true; }
        if (strcmp(r->metric, "battery_volts") == 0) { *out_val = d.battery_volts; return true; }
        if (strcmp(r->metric, "battery_temp_c") == 0) { *out_val = d.battery_temp_c; return true; }
        if (strcmp(r->metric, "inverter_temp_c") == 0) { *out_val = d.inverter_temp_c; return true; }
        if (strcmp(r->metric, "pv_today_kwh") == 0) { *out_val = d.pv_today_kwh; return true; }
        if (strcmp(r->metric, "load_today_kwh") == 0) { *out_val = d.load_today_kwh; return true; }
        return false;
    }
    if (strcmp(r->source, "plug") == 0) {
        return read_tuya_dev_metric(TUYA_KIND_PLUG, r->target_name, r->metric, out_val, out_label, label_sz);
    }
    if (strcmp(r->source, "sensor") == 0) {
        return read_tuya_dev_metric(TUYA_KIND_SENSOR, r->target_name, r->metric, out_val, out_label, label_sz);
    }
    if (strcmp(r->source, "dehum") == 0) {
        return read_tuya_dev_metric(TUYA_KIND_DEHUM, r->target_name, r->metric, out_val, out_label, label_sz);
    }
    if (strcmp(r->source, "ac") == 0) {
        ac_state_t st;
        char err[64] = {0};
        if (!ac_control_get_state(&st, err, sizeof(err)) || !st.valid) return false;
        snprintf(out_label, label_sz, "%s", r->target_name[0] ? r->target_name : "Aer Conditionat");
        if (strcmp(r->metric, "power") == 0) { *out_val = st.power ? 1.0 : 0.0; return true; }
        if (strcmp(r->metric, "temp") == 0) { *out_val = st.has_current_temp ? st.current_temp : st.target_temp; return true; }
        return false;
    }
    return false;
}

static void ai_rules_eval_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10000));
    while (1) {
        if (wifi_manager_is_connected()) {
            bool has_tg = (g_settings.tg_bot_token[0] != '\0' && g_settings.tg_chat_id[0] != '\0');
            time_t now_t = time(NULL);
            struct tm tmi;
            localtime_r(&now_t, &tmi);
            int64_t now_s = esp_timer_get_time() / 1000000LL;

            ai_rule_t snap[MAX_AI_RULES];
            int count = 0;
            if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                count = s_rule_count;
                memcpy(snap, s_rules, (size_t)count * sizeof(ai_rule_t));
                xSemaphoreGive(s_rules_mutex);
            }

            for (int i = 0; i < count; i++) {
                ai_rule_t *r = &snap[i];
                if (!r->has_action && !has_tg) continue;
                if (!r->enabled || !rule_in_window(r->start_hhmm, r->end_hhmm, &tmi)) {
                    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                        if (i < s_rule_count && strcmp(s_rules[i].id, r->id) == 0) s_rules[i].cond_since_ts = 0;
                        xSemaphoreGive(s_rules_mutex);
                    }
                    continue;
                }
                int64_t cd_sec = (int64_t)r->cooldown_min * 60;
                if (r->last_triggered_ts > 0 && (now_s - r->last_triggered_ts) < cd_sec) {
                    continue;
                }
                double val = 0.0;
                char label[64] = {0};
                if (!read_rule_metric(r, &val, label, sizeof(label))) continue;

                if (!rule_compare(val, r->op, r->threshold)) {
                    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                        if (i < s_rule_count && strcmp(s_rules[i].id, r->id) == 0) s_rules[i].cond_since_ts = 0;
                        xSemaphoreGive(s_rules_mutex);
                    }
                    continue;
                }

                if (r->min_minutes > 0) {
                    int64_t since = r->cond_since_ts;
                    if (since == 0) {
                        if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                            if (i < s_rule_count && strcmp(s_rules[i].id, r->id) == 0) s_rules[i].cond_since_ts = now_s;
                            xSemaphoreGive(s_rules_mutex);
                        }
                        continue;
                    }
                    if ((now_s - since) < (int64_t)r->min_minutes * 60) continue;
                }

                bool triggered_ok = false;
                char act_status[160] = {0};
                if (r->has_action) {
                    cJSON *cmd_obj = r->action_cmd_json[0] ? cJSON_Parse(r->action_cmd_json) : NULL;
                    char act_err[128] = {0};
                    bool act_ok = ai_exec_device_action(r->action_target_type, r->action_target_name, cmd_obj, act_err, sizeof(act_err));
                    if (cmd_obj) cJSON_Delete(cmd_obj);
                    triggered_ok = act_ok;
                    snprintf(act_status, sizeof(act_status),
                             act_ok ? "\nAc\xC8\x9Biune executat\xC4\x83: %s (%s)" : "\nEroare ac\xC8\x9Biune (%s): %s",
                             r->action_target_type,
                             act_ok ? (r->action_target_name[0] ? r->action_target_name : "OK") : act_err);
                }

                if (has_tg) {
                    char msg[640];
                    snprintf(msg, sizeof(msg),
                             "\xF0\x9F\x91\x81\xEF\xB8\x8F Argus AI — Regula #%d\n%s\n"
                             "Dispozitiv: %s\nValoare: %.2f (%s %s %.1f)\nOra: %02d:%02d:%02d%s",
                             i + 1, r->text, label, val, r->metric, r->op, r->threshold,
                             tmi.tm_hour, tmi.tm_min, tmi.tm_sec, act_status);
                    if (telegram_notify_send(msg) == ESP_OK && !r->has_action) {
                        triggered_ok = true;
                    }
                }

                if (triggered_ok) {
                    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(300)) == pdTRUE) {
                        if (i < s_rule_count && strcmp(s_rules[i].id, r->id) == 0) {
                            s_rules[i].cond_since_ts = 0;
                            s_rules[i].last_triggered_ts = now_s;
                            format_now_str(s_rules[i].last_triggered_at, sizeof(s_rules[i].last_triggered_at));
                            save_rules_locked();
                        }
                        xSemaphoreGive(s_rules_mutex);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15000));
    }
}

static void tg_bot_poll_task(void *arg)
{
    (void)arg;
    long long offset = 0;
    vTaskDelay(pdMS_TO_TICKS(6000));

    char *rx_buf = heap_caps_calloc(1, 16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rx_buf) rx_buf = calloc(1, 16384);
    char *reply = heap_caps_calloc(1, 3200, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!reply) reply = calloc(1, 3200);
    if (!rx_buf || !reply) {
        free(rx_buf);
        free(reply);
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        if (!wifi_manager_is_connected() || !g_settings.tg_bot_token[0] || !g_settings.tg_chat_id[0]) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        char url[256];
        snprintf(url, sizeof(url),
                 "https://api.telegram.org/bot%s/getUpdates?offset=%lld&timeout=15&allowed_updates=%%5B%%22message%%22%%5D",
                 g_settings.tg_bot_token, offset);

        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 22000,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        esp_err_t err = esp_http_client_open(client, 0);
        int tot = 0;
        if (err == ESP_OK) {
            esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            if (status == 200) {
                while (tot + 1 < 16384) {
                    int r = esp_http_client_read(client, rx_buf + tot, 16383 - tot);
                    if (r <= 0) break;
                    tot += r;
                }
            }
        }
        rx_buf[tot] = '\0';
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (tot > 0) {
            cJSON *root = cJSON_Parse(rx_buf);
            cJSON *res = root ? cJSON_GetObjectItem(root, "result") : NULL;
            if (cJSON_IsArray(res)) {
                cJSON *upd = NULL;
                cJSON_ArrayForEach(upd, res) {
                    cJSON *uid_j = cJSON_GetObjectItem(upd, "update_id");
                    if (cJSON_IsNumber(uid_j)) {
                        long long uid = (long long)uid_j->valuedouble;
                        if (uid >= offset) offset = uid + 1;
                    }
                    cJSON *msg = cJSON_GetObjectItem(upd, "message");
                    if (!cJSON_IsObject(msg)) continue;
                    cJSON *chat = cJSON_GetObjectItem(msg, "chat");
                    cJSON *cid_j = chat ? cJSON_GetObjectItem(chat, "id") : NULL;
                    char cid_str[32] = {0};
                    if (cJSON_IsNumber(cid_j)) snprintf(cid_str, sizeof(cid_str), "%.0f", cid_j->valuedouble);
                    else if (cJSON_IsString(cid_j)) snprintf(cid_str, sizeof(cid_str), "%s", cid_j->valuestring);
                    if (strcmp(cid_str, g_settings.tg_chat_id) != 0) continue;

                    cJSON *date_j = cJSON_GetObjectItem(msg, "date");
                    time_t now_t = time(NULL);
                    if (cJSON_IsNumber(date_j) && now_t > 1700000000LL && (now_t - (time_t)date_j->valuedouble) > 300) {
                        continue;
                    }
                    cJSON *txt_j = cJSON_GetObjectItem(msg, "text");
                    if (!cJSON_IsString(txt_j) || !txt_j->valuestring[0]) continue;
                    const char *text = txt_j->valuestring;

                    if (strcmp(text, "/start") == 0 || strcmp(text, "/help") == 0) {
                        telegram_notify_send(
                            "\xF0\x9F\xA4\x96 Argus AI (Deye Smart Energy)\n"
                            "Scrie orice intrebare sau comanda:\n"
                            "• /reguli — lista alertelor salvate\n"
                            "• \"Daca priza Bucatarie trece de 10W intre 19:00 si 06:00, anunta-ma\"\n"
                            "• \"Sterge regula 1\" / \"Opreste regula 2\"");
                    } else if (strcmp(text, "/reguli") == 0) {
                        ai_rules_format_context(reply, 3200);
                        telegram_notify_send(reply);
                    } else {
                        bool changed = false;
                        if (argus_ask_text(text, "", reply, 3200, &changed)) {
                            telegram_notify_send(reply);
                        }
                    }
                }
            }
            if (root) cJSON_Delete(root);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}

void ai_rules_init(void)
{
    if (!s_rules_mutex) {
        s_rules_mutex = xSemaphoreCreateMutex();
    }
    if (xSemaphoreTake(s_rules_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        load_rules_locked();
        xSemaphoreGive(s_rules_mutex);
    }
    xTaskCreate(ai_rules_eval_task, "ai_rules_eval", 6144, NULL, 3, NULL);
    xTaskCreate(tg_bot_poll_task, "tg_bot_poll", 10240, NULL, 3, NULL);
}
