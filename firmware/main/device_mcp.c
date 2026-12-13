#include "device_mcp.h"
#include "app_version.h"
#include "rgb_control.h"
#include "camera_preview.h"
#include "camera_vision.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#define DEVICE_TOOL_COUNT 9
typedef struct {
    unsigned checks;
    bool advertised, malformed, url_present, url_valid, token_present, token_valid;
} vision_probe_t;
_Static_assert(sizeof(vision_probe_t) <= 12, "Keep passive vision diagnostics small");
typedef struct {
    bool initialized, tools_listed;
    unsigned requests, tool_calls, successful_changes, errors, replies, send_failures;
    unsigned camera_requests;
    char last_method[40], last_tool[64], last_error[128];
    vision_probe_t vision;
} mcp_state_t;
static mcp_state_t s;

/* Inspect borrowed initialize parameters only. Never copy URLs/tokens, start an
 * upload, allocate a frame, or add a connection/task for this diagnostic. */
static bool vision_url_valid(const char *url)
{
    if (!url) return false;
    const char *host = !strncmp(url, "https://", 8) ? url + 8 :
                       !strncmp(url, "http://", 7) ? url + 7 : NULL;
    if (!host || !*host || strchr("/?#:", *host)) return false;
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p)
        if (*p <= 32 || *p == 127) return false;
    return true; /* Shape check only; neither connectivity nor auth is tested. */
}

static vision_probe_t inspect_vision(const cJSON *params)
{
    vision_probe_t probe = {0};
    const cJSON *caps = cJSON_GetObjectItemCaseSensitive(params, "capabilities");
    if (!caps) return probe;
    if (!cJSON_IsObject(caps)) { probe.malformed = true; return probe; }
    const cJSON *vision = cJSON_GetObjectItemCaseSensitive(caps, "vision");
    if (!vision) return probe;
    probe.advertised = true;
    if (!cJSON_IsObject(vision)) { probe.malformed = true; return probe; }
    const cJSON *url = cJSON_GetObjectItemCaseSensitive(vision, "url");
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(vision, "token");
    probe.url_present = cJSON_IsString(url) && url->valuestring && *url->valuestring;
    probe.url_valid = probe.url_present && vision_url_valid(url->valuestring);
    probe.token_present = token != NULL;
    probe.token_valid = cJSON_IsString(token) && token->valuestring && *token->valuestring;
    probe.malformed = (url && !cJSON_IsString(url)) || (token && !cJSON_IsString(token));
    return probe;
}

static const char *vision_status(const vision_probe_t *probe)
{
    if (!probe->checks) return "pending";
    if (probe->malformed) return "invalid_parameters";
    if (!probe->advertised) return "not_provided";
    if (!probe->url_present) return "url_missing";
    if (!probe->url_valid) return "url_invalid";
    return "endpoint_received";
}

/* Fixed RGB/preview and one explicit native-photo recognition tool. Model
 * messages cannot select GPIOs or an upload destination, or access storage. */
static const char TOOLS[] =
    "{\"tools\":["
    "{\"name\":\"self.get_device_status\",\"description\":\"Get actual core board RGB light, active effect configuration and USB camera status. Use before relative changes such as faster/slower or brighter/dimmer; adjust period_ms inversely to speed.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}"
    ",{\"name\":\"self.rgb_light.set_power\",\"description\":\"Turn the core board RGB light on or off. For requests to open or close the light, call this tool. Keeps its color; power-on restores 15 percent if brightness was zero. Stops any running light effect; it will not restart itself.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\",\"description\":\"true to turn on, false to turn off\"}},\"required\":[\"on\"],\"additionalProperties\":false}}"
    ",{\"name\":\"self.rgb_light.set_color\",\"description\":\"Set the core board RGB light color and turn it on. Red=(255,0,0), green=(0,255,0), blue=(0,0,255), yellow=(255,255,0), white=(255,255,255), purple=(255,0,255). Brightness is optional and otherwise preserved. Stops any running light effect and shows a steady color. To change animation colors use set_effect instead.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"red\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"green\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"blue\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100,\"description\":\"Optional brightness percent\"}},\"required\":[\"red\",\"green\",\"blue\"],\"additionalProperties\":false}}"
    ",{\"name\":\"self.rgb_light.set_brightness\",\"description\":\"Set core board RGB light brightness in percent, keeping its color. Positive brightness turns it on; zero turns it off. For half brightness use 50. Positive brightness preserves a running effect and its timing; zero cancels it.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100}},\"required\":[\"brightness\"],\"additionalProperties\":false}}"
    ",{\"name\":\"self.rgb_light.set_effect\",\"description\":\"Run a local RGB light effect; return immediately, do not loop tool calls. The single core LED supports static (steady), rainbow (smooth full color wheel), cycle (jump between chosen colors), fade (smoothly blend chosen colors), breathe (one color fades in/out), blink (one color flashes). Supply colors to match user requests. period_ms is one color step for cycle/fade, one full cycle for rainbow/breathe/blink; smaller is faster. repetitions counts full cycles (whole palette for cycle/fade); duration_seconds limits total runtime. 0 means unlimited; earliest limit wins. end_off=true turns off at the limit; false holds the last displayed color. Optional fields preserve the current configuration only when the same effect is running; otherwise defaults are period=1000ms, brightness=current or 15, unlimited time/repeats, duty=50, end_off=true. Default cycle/fade colors are seven colors; other modes use current color. Each call restarts timing, including a speed change. Use get_device_status first for relative changes. Use stop_effect to freeze, or set_power(false) to stop and switch off. This runs locally even without cloud connection.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"effect\":{\"type\":\"string\",\"enum\":[\"static\",\"rainbow\",\"cycle\",\"fade\",\"breathe\",\"blink\"]},\"colors\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":8,\"items\":{\"type\":\"object\",\"properties\":{\"red\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255,\"description\":\"red channel\"},\"green\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255,\"description\":\"green channel\"},\"blue\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255,\"description\":\"blue channel\"}},\"required\":[\"red\",\"green\",\"blue\"],\"additionalProperties\":false},\"description\":\"Ordered custom RGB palette. cycle/fade use all colors; static/breathe/blink use first; rainbow uses its own wheel.\"},\"period_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":60000,\"description\":\"Full-cycle or per-color interval in milliseconds; halve to run twice as fast.\"},\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100,\"description\":\"Maximum brightness percent.\"},\"duration_seconds\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":86400,\"description\":\"Stop after this many seconds; 0 unlimited.\"},\"repetitions\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":10000,\"description\":\"Number of full cycles; 0 unlimited. E.g. blink three times uses 3.\"},\"duty_percent\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":99,\"description\":\"For blink: percent of each cycle that is lit; default 50.\"},\"end_off\":{\"type\":\"boolean\",\"description\":\"At completion: true switches off (default), false freezes current frame.\"}},\"required\":[\"effect\"],\"additionalProperties\":false}}"
    ",{\"name\":\"self.rgb_light.stop_effect\",\"description\":\"Immediately stop the RGB animation. off=false (default) freezes its currently displayed color; off=true also turns the light off. Does not wait for the animation to finish.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"off\":{\"type\":\"boolean\"}},\"additionalProperties\":false}}"
    ",{\"name\":\"self.camera.set_preview\",\"description\":\"Open or close the external USB camera live preview on the TFT screen. Call with enabled=true to open/show the camera, enabled=false to close/hide it and restore conversation text. Microphone conversation remains available during preview. Returns request acceptance and current status; USB startup is asynchronous, so accepted does not mean an image is already displayed. Repeated opening keeps a healthy preview running. This tool does not take photos, record video, upload images or analyze what the camera sees.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"enabled\":{\"type\":\"boolean\",\"description\":\"true to open camera preview, false to close it\"}},\"required\":[\"enabled\"],\"additionalProperties\":false}}"
    ",{\"name\":\"self.camera.get_status\",\"description\":\"Query USB camera preview status, including whether opening was requested, USB power, live frames and any startup error. Does not turn it on. No camera image is returned; use this to check asynchronous startup rather than claiming a picture is visible immediately.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}"
    ",{\"name\":\"self.camera.take_photo\",\"description\":\"Take one fresh native-resolution photo from the external USB camera and explain it. Call when the user asks you to look, identify a person/object, read something or describe what the camera sees. Supply their visual question. Temporarily use the highest feasible advertised camera mode, then restore preview. Upload the native JPEG or quality-90 native YUY2 JPEG, never cropped/scaled TFT pixels. Camera may be off beforehand. Only one photo is uploaded per call; nothing is stored locally. Return the vision service analysis to answer the user. If the call fails, tell the user it failed; never invent image contents.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"question\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":1024,\"description\":\"The user's question about this fresh photo\"}},\"required\":[\"question\"],\"additionalProperties\":false}}"
    "]}";

static void record_error(const char *message)
{
    portENTER_CRITICAL(&s_lock);
    ++s.errors;
    snprintf(s.last_error, sizeof(s.last_error), "%s", message);
    portEXIT_CRITICAL(&s_lock);
}

static cJSON *response(const cJSON *id)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON *identity = id ? cJSON_Duplicate(id, true) : cJSON_CreateNull();
    if (!identity || !cJSON_AddStringToObject(root, "jsonrpc", "2.0") ||
        !cJSON_AddItemToObject(root, "id", identity)) {
        cJSON_Delete(identity); cJSON_Delete(root); return NULL;
    }
    return root;
}

static cJSON *rpc_error(const cJSON *id, int code, const char *message)
{
    record_error(message);
    cJSON *root = response(id);
    cJSON *error = root ? cJSON_AddObjectToObject(root, "error") : NULL;
    if (!error || !cJSON_AddNumberToObject(error, "code", code) ||
        !cJSON_AddStringToObject(error, "message", message)) {
        cJSON_Delete(root); return NULL;
    }
    return root;
}

static cJSON *effect_json(void)
{
    rgb_effect_status_t e; rgb_control_effect_get(&e);
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddBoolToObject(root, "active", e.active) ||
        !cJSON_AddStringToObject(root, "mode", e.active ? rgb_effect_name(e.config.mode) : "static") ||
        !cJSON_AddNumberToObject(root, "period_ms", e.config.period_ms) ||
        !cJSON_AddNumberToObject(root, "duration_seconds", e.config.duration_seconds) ||
        !cJSON_AddNumberToObject(root, "repetitions", e.config.repetitions) ||
        !cJSON_AddNumberToObject(root, "duty_percent", e.config.duty_percent) ||
        !cJSON_AddBoolToObject(root, "end_off", e.config.end_off) ||
        !cJSON_AddNumberToObject(root, "elapsed_ms", (double)e.elapsed_ms) ||
        !cJSON_AddStringToObject(root, "last_error", esp_err_to_name(e.last_error))) {
        cJSON_Delete(root); return NULL;
    }
    cJSON *colors = cJSON_AddArrayToObject(root, "colors");
    if (!colors) { cJSON_Delete(root); return NULL; }
    for (unsigned i = 0; i < e.config.color_count; ++i) {
        const rgb_color_t *c = &e.config.colors[i];
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddNumberToObject(item, "red", c->r) ||
            !cJSON_AddNumberToObject(item, "green", c->g) || !cJSON_AddNumberToObject(item, "blue", c->b) ||
            !cJSON_AddItemToArray(colors, item)) {
            cJSON_Delete(item); cJSON_Delete(root); return NULL;
        }
    }
    return root;
}

static cJSON *rgb_json(void)
{
    rgb_state_t rgb; rgb_control_get(&rgb);
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddBoolToObject(root, "ready", rgb_control_ready()) ||
        !cJSON_AddBoolToObject(root, "on", rgb.on) ||
        !cJSON_AddNumberToObject(root, "red", rgb.r) || !cJSON_AddNumberToObject(root, "green", rgb.g) ||
        !cJSON_AddNumberToObject(root, "blue", rgb.b) || !cJSON_AddNumberToObject(root, "brightness", rgb.brightness) ||
        !cJSON_AddNumberToObject(root, "gpio", 48) || !cJSON_AddNumberToObject(root, "ai_changes", rgb.ai_changes)) {
        cJSON_Delete(root); return NULL;
    }
    cJSON *effect = effect_json();
    if (!effect || !cJSON_AddItemToObject(root, "effect", effect)) {
        cJSON_Delete(effect); cJSON_Delete(root); return NULL;
    }
    return root;
}

static cJSON *camera_json(void)
{
    camera_preview_status_t state; camera_preview_get_status(&state);
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddBoolToObject(root, "initialized", state.initialized) ||
        !cJSON_AddBoolToObject(root, "powered", state.powered) ||
        !cJSON_AddBoolToObject(root, "enabled", state.enabled) ||
        !cJSON_AddBoolToObject(root, "vbus_enabled", state.vbus_enabled) ||
        !cJSON_AddBoolToObject(root, "stream_open", state.stream_open) ||
        !cJSON_AddBoolToObject(root, "live", state.live) ||
        !cJSON_AddBoolToObject(root, "power_fault", state.power_fault) ||
        !cJSON_AddStringToObject(root, "phase", state.phase) ||
        !cJSON_AddStringToObject(root, "hint", state.hint) ||
        !cJSON_AddStringToObject(root, "last_error", esp_err_to_name(state.last_error)) ||
        !cJSON_AddBoolToObject(root, "recording_to_storage", false)) {
        cJSON_Delete(root); return NULL;
    }
    return root;
}

static bool integer(const cJSON *object, const char *name, int maximum, uint8_t *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) || item->valuedouble < 0 ||
        item->valuedouble > maximum || item->valuedouble != item->valueint) return false;
    *value = item->valueint;
    return true;
}

/* Reject unknown and duplicate argument names before touching any hardware. */
static bool arguments(const cJSON *object, const char *const *allowed, unsigned count)
{
    if (!object) return count == 0;
    if (!cJSON_IsObject(object)) return false;
    unsigned seen = 0;
    for (const cJSON *item = object->child; item; item = item->next) {
        unsigned field;
        for (field = 0; field < count; ++field)
            if (item->string && !strcmp(item->string, allowed[field])) break;
        if (field == count || (seen & (1U << field))) return false;
        seen |= 1U << field;
    }
    return true;
}

static bool bounded_integer(const cJSON *object, const char *name, unsigned minimum,
                            unsigned maximum, uint32_t *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!item) return true; /* Optional: leave the caller's default intact. */
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble < minimum || item->valuedouble > maximum ||
        item->valuedouble != item->valueint) return false;
    *value = (uint32_t)item->valueint;
    return true;
}

static bool parse_effect(const cJSON *args, rgb_effect_config_t *out)
{
    static const char *const keys[] = {"effect", "colors", "period_ms", "brightness",
        "duration_seconds", "repetitions", "duty_percent", "end_off"};
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(args, "effect");
    rgb_effect_mode_t parsed;
    if (!arguments(args, keys, 8) || !cJSON_IsString(mode) ||
        !rgb_effect_mode_parse(mode->valuestring, &parsed)) return false;
    rgb_state_t current; rgb_control_get(&current);
    rgb_effect_status_t previous; rgb_control_effect_get(&previous);
    *out = (rgb_effect_config_t){.mode = parsed, .period_ms = 1000, .end_off = true,
        .brightness = current.brightness ? current.brightness : 15, .duty_percent = 50,
        .color_count = 1, .colors = {{current.r, current.g, current.b}}};
    if (previous.active && previous.config.mode == parsed) *out = previous.config;
    else if (parsed == RGB_EFFECT_CYCLE || parsed == RGB_EFFECT_FADE) {
        static const rgb_color_t palette[] = {
            {255,0,0}, {0,255,0}, {0,0,255}, {255,255,0}, {0,255,255}, {255,0,255}, {255,255,255}
        };
        out->color_count = sizeof(palette) / sizeof(palette[0]);
        memcpy(out->colors, palette, sizeof(palette));
    }
    uint32_t brightness = out->brightness, duty = out->duty_percent;
    if (!bounded_integer(args, "period_ms", 100, 60000, &out->period_ms) ||
        !bounded_integer(args, "duration_seconds", 0, 86400, &out->duration_seconds) ||
        !bounded_integer(args, "repetitions", 0, 10000, &out->repetitions) ||
        !bounded_integer(args, "brightness", 0, 100, &brightness) ||
        !bounded_integer(args, "duty_percent", 1, 99, &duty)) return false;
    out->brightness = brightness; out->duty_percent = duty;
    const cJSON *end_off = cJSON_GetObjectItemCaseSensitive(args, "end_off");
    if (end_off) {
        if (!cJSON_IsBool(end_off)) return false;
        out->end_off = cJSON_IsTrue(end_off);
    }
    const cJSON *colors = cJSON_GetObjectItemCaseSensitive(args, "colors");
    if (colors) {
        if (!cJSON_IsArray(colors)) return false;
        int count = cJSON_GetArraySize(colors);
        if (count < 1 || count > RGB_EFFECT_MAX_COLORS) return false;
        out->color_count = count;
        static const char *const color_keys[] = {"red", "green", "blue"};
        for (int i = 0; i < count; ++i) {
            const cJSON *item = cJSON_GetArrayItem(colors, i);
            rgb_color_t *c = &out->colors[i];
            if (!arguments(item, color_keys, 3) || !integer(item, "red", 255, &c->r) ||
                !integer(item, "green", 255, &c->g) || !integer(item, "blue", 255, &c->b)) return false;
        }
    }
    return rgb_effect_valid(out);
}

static cJSON *call_photo(const cJSON *id, const cJSON *args)
{
    static const char *const keys[] = {"question"};
    const cJSON *question = cJSON_GetObjectItemCaseSensitive(args, "question");
    if (!arguments(args, keys, 1) || !cJSON_IsString(question) || !question->valuestring ||
        !*question->valuestring || strlen(question->valuestring) > 1024)
        return rpc_error(id, -32602, "question must be a nonempty string, at most 1024 UTF-8 bytes");
    cJSON *root = response(id), *result = root ? cJSON_AddObjectToObject(root, "result") : NULL;
    cJSON *content = result ? cJSON_AddArrayToObject(result, "content") : NULL;
    cJSON *item = content ? cJSON_CreateObject() : NULL;
    if (!item || !cJSON_AddStringToObject(item, "type", "text") || !cJSON_AddItemToArray(content, item)) {
        cJSON_Delete(item); cJSON_Delete(root); return NULL;
    }
    portENTER_CRITICAL(&s_lock);
    ++s.tool_calls; snprintf(s.last_tool, sizeof(s.last_tool), "%s", "self.camera.take_photo");
    portEXIT_CRITICAL(&s_lock);
    char *analysis = NULL;
    esp_err_t error = camera_vision_explain(question->valuestring, &analysis);
    char failure[160];
    snprintf(failure, sizeof(failure), "Photo recognition failed: %s. Check board power, camera and vision webpage diagnostics. Do not infer image contents.", esp_err_to_name(error));
    if (error != ESP_OK) record_error(failure);
    else { portENTER_CRITICAL(&s_lock); s.last_error[0] = 0; portEXIT_CRITICAL(&s_lock); }
    bool complete = cJSON_AddStringToObject(item, "text", error == ESP_OK && analysis ? analysis : failure) &&
                    cJSON_AddBoolToObject(result, "isError", error != ESP_OK || !analysis);
    free(analysis);
    if (!complete) { cJSON_Delete(root); return NULL; }
    return root;
}

static cJSON *call_tool(const cJSON *id, const cJSON *params)
{
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    if (!cJSON_IsString(name)) return rpc_error(id, -32602, "Missing tool name");
    if (!strcmp(name->valuestring, "self.camera.take_photo")) return call_photo(id, args);
    rgb_state_t value = {0}; unsigned fields = 0;
    rgb_effect_config_t effect = {0};
    bool start_effect = false, stop_effect = false, stop_off = false;
    bool camera_only = false, camera_request = false, enable_camera = false;
    if (!strcmp(name->valuestring, "self.get_device_status")) {
        if (!arguments(args, NULL, 0)) return rpc_error(id, -32602, "This tool takes no arguments");
    } else if (!strcmp(name->valuestring, "self.rgb_light.set_power")) {
        static const char *const keys[] = {"on"};
        const cJSON *on = cJSON_GetObjectItemCaseSensitive(args, "on");
        if (!arguments(args, keys, 1) || !cJSON_IsBool(on)) return rpc_error(id, -32602, "on must be a boolean");
        value.on = cJSON_IsTrue(on); fields = RGB_UPDATE_POWER;
    } else if (!strcmp(name->valuestring, "self.rgb_light.set_color")) {
        static const char *const keys[] = {"red", "green", "blue", "brightness"};
        if (!arguments(args, keys, 4) || !integer(args, "red", 255, &value.r) ||
            !integer(args, "green", 255, &value.g) || !integer(args, "blue", 255, &value.b))
            return rpc_error(id, -32602, "red, green and blue must each be integers 0..255");
        value.on = true; fields = RGB_UPDATE_POWER | RGB_UPDATE_COLOR;
        if (cJSON_GetObjectItemCaseSensitive(args, "brightness")) {
            if (!integer(args, "brightness", 100, &value.brightness)) return rpc_error(id, -32602, "brightness must be an integer 0..100");
            fields |= RGB_UPDATE_BRIGHTNESS;
        }
    } else if (!strcmp(name->valuestring, "self.rgb_light.set_brightness")) {
        static const char *const keys[] = {"brightness"};
        if (!arguments(args, keys, 1) || !integer(args, "brightness", 100, &value.brightness))
            return rpc_error(id, -32602, "brightness must be an integer 0..100");
        value.on = value.brightness != 0; fields = RGB_UPDATE_POWER | RGB_UPDATE_BRIGHTNESS;
    } else if (!strcmp(name->valuestring, "self.rgb_light.set_effect")) {
        if (!parse_effect(args, &effect)) return rpc_error(id, -32602,
            "Invalid effect: use advertised modes; colors 1..8 RGB objects; period_ms 100..60000; brightness 0..100; duration_seconds 0..86400; repetitions 0..10000; duty_percent 1..99; end_off boolean");
        start_effect = true;
    } else if (!strcmp(name->valuestring, "self.rgb_light.stop_effect")) {
        static const char *const keys[] = {"off"};
        const cJSON *off = cJSON_GetObjectItemCaseSensitive(args, "off");
        if (!arguments(args, keys, 1) || (off && !cJSON_IsBool(off)))
            return rpc_error(id, -32602, "off must be a boolean");
        stop_effect = true; stop_off = cJSON_IsTrue(off);
    } else if (!strcmp(name->valuestring, "self.camera.set_preview")) {
        static const char *const keys[] = {"enabled"};
        const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(args, "enabled");
        if (!arguments(args, keys, 1) || !cJSON_IsBool(enabled))
            return rpc_error(id, -32602, "enabled must be a boolean");
        camera_only = camera_request = true; enable_camera = cJSON_IsTrue(enabled);
    } else if (!strcmp(name->valuestring, "self.camera.get_status")) {
        if (!arguments(args, NULL, 0)) return rpc_error(id, -32602, "This tool takes no arguments");
        camera_only = true;
    } else return rpc_error(id, -32602, "Unknown tool; only RGB light and camera preview controls are exposed");

    cJSON *root = response(id), *result = root ? cJSON_AddObjectToObject(root, "result") : NULL;
    cJSON *content = result ? cJSON_AddArrayToObject(result, "content") : NULL;
    cJSON *item = content ? cJSON_CreateObject() : NULL;
    if (!item || !cJSON_AddStringToObject(item, "type", "text") || !cJSON_AddItemToArray(content, item)) {
        cJSON_Delete(item); cJSON_Delete(root); return NULL;
    }
    portENTER_CRITICAL(&s_lock);
    ++s.tool_calls; snprintf(s.last_tool, sizeof(s.last_tool), "%s", name->valuestring);
    portEXIT_CRITICAL(&s_lock);
    bool rgb_command = fields || start_effect || stop_effect;
    esp_err_t err = start_effect ? rgb_control_effect_start(&effect, true) :
        stop_effect ? rgb_control_effect_stop(stop_off, true) :
        camera_request ? camera_preview_action(enable_camera ? "camera_on" : "camera_off") :
        fields ? rgb_control_update(&value, fields, true) : ESP_OK;
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_lock);
        if (rgb_command) ++s.successful_changes;
        if (camera_request) ++s.camera_requests;
        s.last_error[0] = 0;
        portEXIT_CRITICAL(&s_lock);
    }
    cJSON *status = cJSON_CreateObject();
    if (!status || !cJSON_AddBoolToObject(status, camera_request ? "accepted" : "executed", err == ESP_OK)) {
        cJSON_Delete(status); cJSON_Delete(root); return NULL;
    }
    if (!camera_only) {
        cJSON *state = rgb_json();
        if (!state || !cJSON_AddItemToObject(status, "rgb_light", state)) {
            cJSON_Delete(state); cJSON_Delete(status); cJSON_Delete(root); return NULL;
        }
    }
    if (!rgb_command) {
        cJSON *state = camera_json();
        if (!state || !cJSON_AddItemToObject(status, "camera", state)) {
            cJSON_Delete(state); cJSON_Delete(status); cJSON_Delete(root); return NULL;
        }
    }
    if (camera_request && !cJSON_AddStringToObject(status, "note",
        "Request acceptance only. Camera startup/cleanup is asynchronous; query self.camera.get_status for live frames/errors. Preview does not upload images or record video.")) {
        cJSON_Delete(status); cJSON_Delete(root); return NULL;
    }
    if (err != ESP_OK) {
        char message[96]; snprintf(message, sizeof(message), "%s: %s",
            camera_only ? "Camera preview request failed" : "RGB driver failed", esp_err_to_name(err));
        cJSON_AddStringToObject(status, "error", message); record_error(message);
    }
    char *text = cJSON_PrintUnformatted(status); cJSON_Delete(status);
    bool ok = text && cJSON_AddStringToObject(item, "text", text) && cJSON_AddBoolToObject(result, "isError", err != ESP_OK);
    cJSON_free(text);
    if (!ok) { cJSON_Delete(root); return NULL; }
    return root;
}

cJSON *device_mcp_handle(const cJSON *payload)
{
    if (!cJSON_IsObject(payload)) return rpc_error(NULL, -32600, "Invalid MCP request");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(payload, "id");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(payload, "jsonrpc");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(payload, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(payload, "params");
    /* Responses and notifications cannot change the light. */
    if (!id) return NULL;
    if (!method && (cJSON_GetObjectItemCaseSensitive(payload, "result") ||
                   cJSON_GetObjectItemCaseSensitive(payload, "error"))) return NULL;
    if ((!cJSON_IsNumber(id) && !cJSON_IsString(id)) ||
        (cJSON_IsNumber(id) && !isfinite(id->valuedouble)) ||
        (cJSON_IsString(id) && strlen(id->valuestring) > 128))
        return rpc_error(NULL, -32600, "Invalid request id");
    if (!cJSON_IsString(method)) return rpc_error(id, -32600, "Missing method");
    if (strlen(method->valuestring) >= sizeof(s.last_method)) return rpc_error(id, -32600, "Method name too long");
    if (!cJSON_IsString(version) || strcmp(version->valuestring, "2.0")) return rpc_error(id, -32600, "Expected JSON-RPC 2.0");
    if (params && !cJSON_IsObject(params)) return rpc_error(id, -32602, "params must be an object");
    /* Missing/malformed optional vision data must not reject MCP initialization
     * or change the existing RGB/camera tools. Inspect outside the critical lock. */
    bool initializing = !strcmp(method->valuestring, "initialize");
    vision_probe_t vision = initializing ? inspect_vision(params) : (vision_probe_t){0};
    portENTER_CRITICAL(&s_lock);
    ++s.requests; snprintf(s.last_method, sizeof(s.last_method), "%s", method->valuestring);
    portEXIT_CRITICAL(&s_lock);
    if (!strcmp(method->valuestring, "tools/call")) return call_tool(id, params);
    cJSON *root = response(id), *result = NULL;
    if (!root) return NULL;
    if (!strcmp(method->valuestring, "initialize")) {
        result = cJSON_Parse("{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"esp32s3-peripherals\",\"version\":\"" APP_FIRMWARE_VERSION "\"}}");
    } else if (!strcmp(method->valuestring, "tools/list")) {
        const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(params, "cursor");
        if (cursor && (!cJSON_IsString(cursor) || cursor->valuestring[0])) {
            cJSON_Delete(root); return rpc_error(id, -32602, "No pagination cursor is needed for these tools");
        }
        result = cJSON_Parse(TOOLS);
    } else if (!strcmp(method->valuestring, "ping")) result = cJSON_CreateObject();
    else { cJSON_Delete(root); return rpc_error(id, -32601, "Method not implemented"); }
    if (!result || !cJSON_AddItemToObject(root, "result", result)) {
        cJSON_Delete(result); cJSON_Delete(root); return NULL;
    }
    portENTER_CRITICAL(&s_lock);
    if (initializing) {
        vision.checks = s.vision.checks + 1;
        s.vision = vision;
        s.initialized = true;
    }
    if (!strcmp(method->valuestring, "tools/list")) s.tools_listed = true;
    portEXIT_CRITICAL(&s_lock);
    if (initializing) {
        const cJSON *caps = cJSON_GetObjectItemCaseSensitive(params, "capabilities");
        camera_vision_configure(cJSON_GetObjectItemCaseSensitive(caps, "vision"));
    }
    return root;
}

cJSON *device_mcp_wrap_reply(cJSON *reply, const char *session_id)
{
    if (!reply) return NULL;
    cJSON *message = cJSON_CreateObject();
    bool complete = message && cJSON_AddStringToObject(message, "type", "mcp");
    if (complete && session_id && *session_id)
        complete = cJSON_AddStringToObject(message, "session_id", session_id) != NULL;
    if (complete) complete = cJSON_AddItemToObject(message, "payload", reply);
    if (!complete) {
        cJSON_Delete(reply); cJSON_Delete(message); device_mcp_note_reply(false); return NULL;
    }
    return message;
}

void device_mcp_reset_session(void)
{
    camera_vision_reset_session();
    portENTER_CRITICAL(&s_lock);
    /* Preserve the last completed probe across idle disconnects; the UI marks
     * it historical until the next successful initialize replaces it. */
    s.initialized = s.tools_listed = false;
    portEXIT_CRITICAL(&s_lock);
}

void device_mcp_note_reply(bool sent)
{
    portENTER_CRITICAL(&s_lock);
    if (sent) ++s.replies;
    else { ++s.send_failures; snprintf(s.last_error, sizeof(s.last_error), "MCP reply was not sent"); }
    portEXIT_CRITICAL(&s_lock);
}

void device_mcp_add_state(cJSON *root)
{
    mcp_state_t snapshot;
    portENTER_CRITICAL(&s_lock); snapshot = s; portEXIT_CRITICAL(&s_lock);
    cJSON *mcp = cJSON_AddObjectToObject(root, "mcp");
    cJSON_AddBoolToObject(mcp, "enabled", true);
    cJSON_AddBoolToObject(mcp, "initialized", snapshot.initialized);
    cJSON_AddBoolToObject(mcp, "tools_listed", snapshot.tools_listed);
    cJSON_AddNumberToObject(mcp, "tool_count", DEVICE_TOOL_COUNT);
    cJSON_AddNumberToObject(mcp, "camera_requests", snapshot.camera_requests);
    cJSON_AddNumberToObject(mcp, "requests", snapshot.requests);
    cJSON_AddNumberToObject(mcp, "tool_calls", snapshot.tool_calls);
    cJSON_AddNumberToObject(mcp, "successful_changes", snapshot.successful_changes);
    cJSON_AddNumberToObject(mcp, "errors", snapshot.errors);
    cJSON_AddNumberToObject(mcp, "replies", snapshot.replies);
    cJSON_AddNumberToObject(mcp, "send_failures", snapshot.send_failures);
    cJSON_AddStringToObject(mcp, "last_method", snapshot.last_method);
    cJSON_AddStringToObject(mcp, "last_tool", snapshot.last_tool);
    cJSON_AddStringToObject(mcp, "last_error", snapshot.last_error);
    cJSON *vision = cJSON_AddObjectToObject(mcp, "vision");
    cJSON_AddBoolToObject(vision, "checked", snapshot.vision.checks != 0);
    cJSON_AddBoolToObject(vision, "current_session", snapshot.initialized);
    cJSON_AddNumberToObject(vision, "initialize_count", snapshot.vision.checks);
    cJSON_AddStringToObject(vision, "status", vision_status(&snapshot.vision));
    cJSON_AddBoolToObject(vision, "advertised", snapshot.vision.advertised);
    cJSON_AddBoolToObject(vision, "url_present", snapshot.vision.url_present);
    cJSON_AddBoolToObject(vision, "url_valid", snapshot.vision.url_valid);
    cJSON_AddBoolToObject(vision, "token_present", snapshot.vision.token_present);
    cJSON_AddBoolToObject(vision, "token_valid", snapshot.vision.token_valid);
    cJSON_AddBoolToObject(vision, "recognition_tested", camera_vision_succeeded());
    camera_vision_add_state(root);
    cJSON *rgb = rgb_json();
    if (rgb) cJSON_AddItemToObject(root, "rgb_light", rgb);
}
