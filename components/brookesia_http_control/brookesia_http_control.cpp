/*
 * SPDX-FileCopyrightText: 2026 Ly-Systems-Lab
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:HttpControl"
#include "esp_lib_utils.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <strings.h>

#include "cJSON.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "brookesia_http_control.hpp"
#include "brookesia_hub_commands.hpp"
#include "brookesia_hub_service.hpp"

namespace esp_brookesia::services {

namespace {

constexpr const char *NVS_NS = "httpctl";
constexpr const char *NVS_KEY_TOKEN = "token";
constexpr size_t TOKEN_MAX = 63;          /* 与 hub_config 的 broker 字段同量级 */

constexpr size_t BODY_MAX = 512;          /* 命令 JSON 的硬上限（超过 413） */
constexpr int CMD_TIMEOUT_MS = 5000;      /* 等 LVGL 任务回执的最长时长 */

/* esp_http_server 每个实例都要独占一个控制端口（UDP 127.0.0.1，默认 32768）。
 * Web Console app 的 HTTP 服务用默认值；本服务开机就已启动，不能占用 32768
 * （否则打开 Web Console 时 httpd_start 报 "error in creating ctrl socket"）。
 * 这里固定用 32769。 */
constexpr uint16_t HTTP_CTRL_PORT = 32769;

/* 幂等缓存：带 id 的请求 60 s 内重复到达 ⇒ 回上次结果，不重复执行。
 * 4 个槽 × 256 B = 1 KB 静态；只有 httpd 单任务访问，所以没有锁。 */
constexpr int DEDUP_SLOTS = 4;
constexpr int64_t DEDUP_TTL_US = 60LL * 1000 * 1000;
constexpr size_t DEDUP_BODY_MAX = 256;

struct DedupEntry {
    bool    used;
    int64_t at_us;
    char    id[HubCommands::PENDING_ID_MAX]; /* 与 HubCommands::Pending::id 同宽 */
    char    body[DEDUP_BODY_MAX];
};

DedupEntry g_dedup[DEDUP_SLOTS];

/* ---------- 小工具 ---------- */

std::string loadTokenFromNvs()
{
    std::string out;
    nvs_handle_t handle;
    if (nvs_open(NVS_NS, NVS_READONLY, &handle) != ESP_OK) {
        return out;
    }
    size_t len = 0;
    if (nvs_get_str(handle, NVS_KEY_TOKEN, nullptr, &len) == ESP_OK && len > 1 && len <= TOKEN_MAX + 1) {
        char buf[TOKEN_MAX + 2];
        if (nvs_get_str(handle, NVS_KEY_TOKEN, buf, &len) == ESP_OK) {
            out = buf;
        }
    }
    nvs_close(handle);
    return out;
}

/* 恒定时间比较 —— token 很短，别让时间差泄露前缀（顺手的事）。 */
bool tokenEquals(const char *given, const std::string &expected)
{
    const size_t n = expected.size();
    if (given == nullptr || std::strlen(given) != n) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= static_cast<unsigned char>(given[i] ^ expected[i]);
    }
    return diff == 0;
}

/* Authorization: Bearer <token>（scheme 大小写不敏感）。 */
bool checkAuthorization(httpd_req_t *req, const std::string &token)
{
    if (token.empty()) {
        return false;
    }
    const size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (len == 0 || len > 128) {
        return false;
    }
    char hdr[130] = {};
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    if (strncasecmp(hdr, "Bearer ", 7) != 0) {
        return false;
    }
    return tokenEquals(hdr + 7, token);
}

esp_err_t sendJson(httpd_req_t *req, const char *status, const std::string &body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_sendstr(req, body.c_str());
}

esp_err_t sendJson(httpd_req_t *req, const char *status, const char *body)
{
    return sendJson(req, status, std::string(body));
}

/* 读请求体到 buf（NUL 结尾）。返回字节数；0 = 空体；-1 = 过大；-2 = 读失败。 */
int readBody(httpd_req_t *req, char *buf, size_t cap)
{
    const int total = static_cast<int>(req->content_len);
    if (total <= 0) {
        return 0;
    }
    if (static_cast<size_t>(total) >= cap) {
        return -1;
    }
    int off = 0;
    int timeouts = 0;
    while (off < total) {
        const int r = httpd_req_recv(req, buf + off, static_cast<size_t>(total - off));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 3) {
                return -2;
            }
            continue;
        }
        if (r <= 0) {
            return -2;
        }
        off += r;
    }
    buf[off] = '\0';
    return off;
}

/* 回执 JSON —— 字段与 mqtt_transport.cpp 的 publishAck 保持逐字段一致。 */
std::string buildAckJson(const char *id, const char *cmd, bool ok, const char *error, int closed)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        return std::string();
    }
    const bool failed = (error != nullptr) && (error[0] != '\0');
    const bool good = ok && !failed;

    cJSON_AddNumberToObject(root, "v", 1);
    cJSON_AddStringToObject(root, "id", id != nullptr ? id : "");
    cJSON_AddStringToObject(root, "cmd", cmd != nullptr ? cmd : "");
    cJSON_AddBoolToObject(root, "ok", good);
    if (closed >= 0) {
        cJSON_AddNumberToObject(root, "closed", closed);
    }
    if (failed) {
        cJSON_AddStringToObject(root, "error", error);
    }

    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (printed == nullptr) {
        return std::string();
    }
    std::string out(printed);
    cJSON_free(printed);
    return out;
}

/* ---------- 幂等缓存 ---------- */

const char *dedupLookup(const char *id)
{
    if (id == nullptr || id[0] == '\0') {
        return nullptr;
    }
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < DEDUP_SLOTS; ++i) {
        DedupEntry &e = g_dedup[i];
        if (!e.used || std::strcmp(e.id, id) != 0) {
            continue;
        }
        if (now - e.at_us <= DEDUP_TTL_US) {
            return e.body;
        }
        e.used = false;   /* 过期，清掉 */
    }
    return nullptr;
}

void dedupStore(const char *id, const std::string &body)
{
    if (id == nullptr || id[0] == '\0' || body.size() >= DEDUP_BODY_MAX) {
        return;   /* 存不下就不缓存（功能不受影响，只是重试会再执行一次） */
    }
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < DEDUP_SLOTS; ++i) {
        if (!g_dedup[i].used) {
            slot = i;
            break;
        }
        if (g_dedup[i].at_us < g_dedup[oldest].at_us) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;   /* 槽满了就顶掉最老的 */
    }
    DedupEntry &e = g_dedup[slot];
    e.used = true;
    e.at_us = esp_timer_get_time();
    std::snprintf(e.id, sizeof(e.id), "%s", id);
    std::snprintf(e.body, sizeof(e.body), "%s", body.c_str());
}

/* ---------- 等 LVGL 任务回执的跨任务交接 ----------
 * 生命周期（想清楚才写）：
 *   - 正常：handler 拿 sem 成功 → 读完结果 → 删 sem + delete ctx。
 *   - 超时：handler 在锁里看 done；没 done ⇒ 置 abandoned 直接走，**由回调负责释放**；
 *           已 done ⇒ 回调早把 sem 给出来了，handler 自己收尾释放。
 *   - 这样不会有"handler 栈帧没了回调还往里写"或双释放。 */

constexpr size_t WAIT_ERR_MAX = 24;

struct WaitCtx {
    SemaphoreHandle_t sem = nullptr;
    std::mutex        mu;
    bool              done = false;
    bool              abandoned = false;
    bool              ok = false;
    int               closed = -1;
    char              error[WAIT_ERR_MAX] = {};
};

/* 由 HubCommands 在 **LVGL 任务**里同步调用：只填结果 + 给信号量，绝不阻塞。 */
void onCommandDone(void *ctx, bool ok, const char *error, int closed)
{
    auto *w = static_cast<WaitCtx *>(ctx);
    if (w == nullptr) {
        return;
    }
    bool drop = false;
    {
        std::lock_guard<std::mutex> lk(w->mu);
        w->ok = ok;
        w->closed = closed;
        w->error[0] = '\0';
        if (error != nullptr) {
            std::snprintf(w->error, sizeof(w->error), "%s", error);
        }
        w->done = true;
        if (w->abandoned) {
            drop = true;
        } else {
            xSemaphoreGive(w->sem);
        }
    }
    if (drop) {
        /* handler 已经超时走了 —— 这里收尾。 */
        vSemaphoreDelete(w->sem);
        delete w;
    }
}

void freeWaitCtx(WaitCtx *w)
{
    if (w == nullptr) {
        return;
    }
    if (w->sem != nullptr) {
        vSemaphoreDelete(w->sem);
    }
    delete w;
}

} // namespace

HttpControlService &HttpControlService::getInstance()
{
    static HttpControlService instance;
    return instance;
}

void HttpControlService::reloadToken()
{
    std::string t = loadTokenFromNvs();
    std::lock_guard<std::mutex> lk(_token_mutex);
    _token = std::move(t);
    ESP_UTILS_LOGI("HTTP 控制 token：%s（%u 字符）",
                   _token.empty() ? "未配置（命令一律 503）" : "已配置",
                   static_cast<unsigned>(_token.size()));
}

bool HttpControlService::saveToken(const std::string &token)
{
    /* 只接受可见 ASCII：token 要放进 `Authorization: Bearer …` 这一行，
     * 空白 / 控制字符 / 非 ASCII 会把 HTTP 头弄坏（也免得长度按 UTF-8 字节算糊涂）。 */
    if (token.size() > TOKEN_MAX) {
        ESP_UTILS_LOGW("saveToken: 长度 %u 超过上限 %u", static_cast<unsigned>(token.size()),
                       static_cast<unsigned>(TOKEN_MAX));
        return false;
    }
    for (unsigned char ch : token) {
        if (ch <= 0x20 || ch >= 0x7f) {
            ESP_UTILS_LOGW("saveToken: 含空白/控制/非 ASCII 字符（0x%02x）", static_cast<unsigned>(ch));
            return false;
        }
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NS, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_UTILS_LOGE("saveToken: nvs_open 失败");
        return false;
    }
    esp_err_t err;
    if (token.empty()) {
        err = nvs_erase_key(handle, NVS_KEY_TOKEN);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;   /* 本来就没有 ⇒ 目标状态已达成 */
        }
    } else {
        err = nvs_set_str(handle, NVS_KEY_TOKEN, token.c_str());
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_UTILS_LOGE("saveToken: 写 NVS 失败：%s", esp_err_to_name(err));
        return false;
    }

    reloadToken();   /* 立即生效，不用重启 */
    return true;
}

std::string HttpControlService::currentToken() const
{
    std::lock_guard<std::mutex> lk(_token_mutex);
    return _token;
}

bool HttpControlService::start()
{
    if (_server != nullptr) {
        return true;   /* 幂等 */
    }

    reloadToken();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_PORT;
    cfg.ctrl_port = HTTP_CTRL_PORT;   /* 别和 Web Console 的默认 32768 相撞 */
    /* 只服务一条 JSON 命令，不需要 Web Console 那份 12 KB 栈。
     * 这一档（6144 / 4 路由 / 4 连接）实测约占 8 KB 内部 RAM，停止后完整归还。 */
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 4;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;

    const esp_err_t err = httpd_start(&_server, &cfg);
    if (err != ESP_OK) {
        ESP_UTILS_LOGE("httpd_start 失败（端口 %u）：%s", static_cast<unsigned>(HTTP_PORT),
                       esp_err_to_name(err));
        _server = nullptr;
        return false;
    }

    httpd_uri_t ping = {};
    ping.uri = "/api/control/ping";
    ping.method = HTTP_GET;
    ping.handler = &HttpControlService::_hPing;
    ping.user_ctx = nullptr;
    if (httpd_register_uri_handler(_server, &ping) != ESP_OK) {
        ESP_UTILS_LOGE("注册 /api/control/ping 失败");
    }

    httpd_uri_t ctrl = {};
    ctrl.uri = "/api/control";
    ctrl.method = HTTP_POST;
    ctrl.handler = &HttpControlService::_hControl;
    ctrl.user_ctx = nullptr;
    if (httpd_register_uri_handler(_server, &ctrl) != ESP_OK) {
        ESP_UTILS_LOGE("注册 /api/control 失败");
    }

    ESP_UTILS_LOGI("HTTP 控制服务已启动：:8080（POST /api/control，GET /api/control/ping）");
    return true;
}

void HttpControlService::stop()
{
    if (_server != nullptr) {
        httpd_stop(_server);
        _server = nullptr;
        ESP_UTILS_LOGI("HTTP 控制服务已停止");
    }
}

/* GET /api/control/ping —— 只证明"服务活着"，不含敏感信息、不需要 token。 */
esp_err_t HttpControlService::_hPing(httpd_req_t *req)
{
    HttpControlService &self = getInstance();
    bool configured = false;
    {
        std::lock_guard<std::mutex> lk(self._token_mutex);
        configured = !self._token.empty();
    }
    char body[128];
    std::snprintf(body, sizeof(body),
                  "{\"ok\":true,\"service\":\"p4-http-control\",\"v\":1,\"configured\":%s}",
                  configured ? "true" : "false");
    return sendJson(req, "200 OK", body);
}

/* POST /api/control —— 校验 token → 解析 → 去重 → 入队 HubCommands → 等同一条 ack 回 200。 */
esp_err_t HttpControlService::_hControl(httpd_req_t *req)
{
    HttpControlService &self = getInstance();

    std::string token;
    {
        std::lock_guard<std::mutex> lk(self._token_mutex);
        token = self._token;
    }
    if (token.empty()) {
        return sendJson(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"not_configured\"}");
    }
    if (!checkAuthorization(req, token)) {
        ESP_UTILS_LOGW("HTTP 控制：鉴权失败（缺少或错误的 Authorization: Bearer）");
        return sendJson(req, "401 Unauthorized", "{\"ok\":false,\"error\":\"unauthorized\"}");
    }

    char body[BODY_MAX];
    const int got = readBody(req, body, sizeof(body));
    if (got == -1) {
        return sendJson(req, "413 Payload Too Large", "{\"ok\":false,\"error\":\"body_too_large\"}");
    }
    if (got <= 0) {
        return sendJson(req, "400 Bad Request", "{\"ok\":false,\"error\":\"empty_body\"}");
    }

    cJSON *root = cJSON_Parse(body);
    if (root == nullptr) {
        return sendJson(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_json\"}");
    }
    std::string id;
    std::string cmd;
    std::string arg;
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *jcmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    const cJSON *jarg = cJSON_GetObjectItemCaseSensitive(root, "arg");
    if (cJSON_IsString(jid) && jid->valuestring != nullptr) {
        id = jid->valuestring;
    }
    if (cJSON_IsString(jcmd) && jcmd->valuestring != nullptr) {
        cmd = jcmd->valuestring;
    }
    if (cJSON_IsString(jarg) && jarg->valuestring != nullptr) {
        arg = jarg->valuestring;
    }
    cJSON_Delete(root);

    if (cmd.empty()) {
        return sendJson(req, "400 Bad Request", "{\"ok\":false,\"error\":\"missing_cmd\"}");
    }
    /* 与 HubCommands::Pending 的字段宽度对齐（引用同一组常量）；
     * 超长直接拒（不静默截断 id，免得对不上回执）。 */
    if (id.size() >= HubCommands::PENDING_ID_MAX || cmd.size() >= HubCommands::PENDING_CMD_MAX ||
            arg.size() >= HubCommands::PENDING_ARG_MAX) {
        return sendJson(req, "400 Bad Request", "{\"ok\":false,\"error\":\"field_too_long\"}");
    }

    /* 幂等：同 id 60 s 内重复到达 ⇒ 直接回上次结果，不重复执行。 */
    if (const char *cached = dedupLookup(id.c_str())) {
        ESP_UTILS_LOGI("HTTP 控制：id=%s 重复到达（60s 内）⇒ 回上次结果，不重复执行", id.c_str());
        return sendJson(req, "200 OK", cached);
    }

    WaitCtx *w = new (std::nothrow) WaitCtx();
    if (w == nullptr) {
        return sendJson(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"no_mem\"}");
    }
    w->sem = xSemaphoreCreateBinary();
    if (w->sem == nullptr) {
        freeWaitCtx(w);
        return sendJson(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"no_mem\"}");
    }

    chat::Command c;
    c.id = id;
    c.cmd = cmd;
    c.arg = arg;

    if (!HubCommands::getInstance().submit(c, &onCommandDone, w)) {
        freeWaitCtx(w);
        /* 执行器没就绪 / 队列满 —— 回一条和 MQTT 同形的 busy ack。 */
        ESP_UTILS_LOGW("HTTP 控制：命令队列满或执行器未就绪，拒绝 cmd=%s", cmd.c_str());
        return sendJson(req, "200 OK", buildAckJson(id.c_str(), cmd.c_str(), false, "busy", -1));
    }

    const bool signaled = xSemaphoreTake(w->sem, pdMS_TO_TICKS(CMD_TIMEOUT_MS)) == pdTRUE;
    if (!signaled) {
        bool already_done = false;
        {
            std::lock_guard<std::mutex> lk(w->mu);
            already_done = w->done;
            if (!already_done) {
                w->abandoned = true;   /* 回调稍后来时由它释放 */
            }
        }
        if (!already_done) {
            ESP_UTILS_LOGW("HTTP 控制：等回执超时（%d ms）id=%s cmd=%s", CMD_TIMEOUT_MS,
                           id.c_str(), cmd.c_str());
            return sendJson(req, "504 Gateway Timeout",
                            buildAckJson(id.c_str(), cmd.c_str(), false, "timeout", -1));
        }
    }

    bool ok = false;
    int closed = -1;
    char error[WAIT_ERR_MAX] = {};
    {
        std::lock_guard<std::mutex> lk(w->mu);
        ok = w->ok;
        closed = w->closed;
        std::snprintf(error, sizeof(error), "%s", w->error);
    }
    freeWaitCtx(w);

    const bool failed = error[0] != '\0';
    std::string ack = buildAckJson(id.c_str(), cmd.c_str(), ok, failed ? error : nullptr, closed);
    if (ack.empty()) {
        return sendJson(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"no_mem\"}");
    }

    dedupStore(id.c_str(), ack);
    ESP_UTILS_LOGI("HTTP 控制回执 id=%s cmd=%s ok=%d%s%s", id.c_str(), cmd.c_str(),
                   (ok && !failed) ? 1 : 0, failed ? " error=" : "", failed ? error : "");
    return sendJson(req, "200 OK", ack);
}

} // namespace esp_brookesia::services
