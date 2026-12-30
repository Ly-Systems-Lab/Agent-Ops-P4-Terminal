/*
 * SPDX-FileCopyrightText: 2026 Ly-Systems-Lab
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * P4 的「直连 HTTP 控制」传输层 —— MQTT 反控之外的第二条传输。
 *
 * 定位：
 *   - MQTT（HubService）仍是总线：编排 / 告警 / 回执配对走它；
 *   - 本服务让同局域网的控制器（比特 / curl / 别的 Agent）**不经过 broker**
 *     直接打设备 HTTP：`POST http://<p4-ip>:8080/api/control`。
 *   - 两条传输共用**同一个执行器**（HubCommands）和**同一张指令表**
 *     （music / aichat / close_all）—— 本组件只负责"收报文 → 校验 → 入队 → 把 ack 原样回给 HTTP"。
 *
 * 报文（与 MQTT 完全一致）：
 *   请求  {"v":1,"id":"…","cmd":"music","arg":"close"}
 *   回执  {"v":1,"id":"…","cmd":"music","ok":true}
 *         {"v":1,"id":"…","cmd":"music","ok":false,"error":"bad_arg"}
 *         （close_all 额外带 "closed":N）
 *   鉴权  Authorization: Bearer <token>
 *   token 存在 NVS（namespace `httpctl`，key `token`）；**没配 token ⇒ 命令一律 503**。
 *   token 不进日志；设置页保存后调 reloadToken() 立即生效（不用重启）。
 *
 * 为什么端口是 8080 而不是 80：
 *   80 被 Web Console 的 httpd 占着（用户点开「Web Console」app 才起，且它有自己的
 *   Stop Server 按钮）。两个 server 分开，谁停谁都不影响对方。
 *
 * 线程约定：
 *   - handler 跑在 **esp_http_server 任务**（单任务串行）里；
 *   - 命令仍然只经过 HubCommands 的队列 → 由 **LVGL 任务**执行；
 *   - 这里**绝不碰 LVGL**：只 xQueueSend、等信号量（最多 5 s）。
 *
 * 幂等：带 `id` 的请求 60 s 内重复到达 ⇒ 直接回上次的结果、不重复执行
 * （HTTP 客户端天然会重试；MQTT 那条传输不走这层去重）。
 */
#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include "esp_http_server.h"

namespace esp_brookesia::services {

class HttpControlService {
public:
    /** 固定端口。80 留给 Web Console（见文件头说明）。 */
    static constexpr uint16_t HTTP_PORT = 8080;

    static HttpControlService &getInstance();

    HttpControlService(const HttpControlService &) = delete;
    HttpControlService &operator=(const HttpControlService &) = delete;

    /**
     * 开机调用一次。**幂等**。
     *
     * token 没配也会把 server 起起来（命令一律 503）—— 这样设置页/以后任何写入
     * 之后调 `reloadToken()` 就能立即生效，不必重启整机。
     *
     * @return true = HTTP server 在跑（不代表 token 已配）
     */
    bool start();

    void stop();

    /** 重读 NVS 里的 token。设置页保存后调；下一条请求立即生效。 */
    void reloadToken();

    /**
     * 写 NVS 并立即生效（设置页保存时调）。
     * @param token 新 token（只允许可见 ASCII、≤63 字符）；**空串 = 清除**（之后所有命令回 503）
     * @return false = 内容不合法 或 NVS 写失败
     */
    bool saveToken(const std::string &token);

    /** 当前生效的 token 副本（设置页回填用）。**不要打日志。** */
    std::string currentToken() const;

    bool isRunning() const
    {
        return _server != nullptr;
    }

private:
    HttpControlService() = default;
    ~HttpControlService() = default;

    static esp_err_t _hPing(httpd_req_t *req);
    static esp_err_t _hControl(httpd_req_t *req);

    httpd_handle_t _server = nullptr;

    mutable std::mutex _token_mutex;
    std::string        _token;
};

} // namespace esp_brookesia::services
