#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SYS_AGENT_DEFAULT_PORT 7777

int agent_server_init(uint16_t port);
void agent_server_exit(void);
/* Run one poll iteration; returns false if server socket must be restarted */
bool agent_server_poll(void);
