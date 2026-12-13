#pragma once
#include "esp_http_server.h"
/* LAN draft display and one-shot user-confirmation receipt, no SMTP/credentials. */
esp_err_t mail_bridge_init(void);
void mail_bridge_poll(void);
esp_err_t mail_bridge_handler(httpd_req_t *req);
