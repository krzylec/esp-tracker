#pragma once
// Internal to the wifi_mgr component (not part of the public API).

/** Captive-portal DNS on the setup AP interface. Idempotent; stop frees the task and its stack. */
void dns_server_start(void);
void dns_server_stop(void);
