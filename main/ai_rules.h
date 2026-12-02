#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

void ai_rules_init(void);
void ai_rules_get_json(char *out_json, size_t out_sz);
bool ai_rules_add_from_json(const cJSON *rule_obj, int *out_index);
bool ai_rules_delete(int index_1based);
bool ai_rules_toggle(int index_1based, int force_state);
bool ai_rules_clear_all(void);
void ai_rules_format_context(char *out, size_t out_sz);
void ai_rules_process_ai_tags(char *reply, bool *out_changed);

// Implemented in local_web_server.c
bool argus_ask_text(const char *question, const char *bat_info,
                    char *out_reply, size_t out_sz, bool *out_rules_changed);

#ifdef __cplusplus
}
#endif
