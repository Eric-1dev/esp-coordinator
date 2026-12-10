#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start a tiny DNS responder on UDP :53 that answers every A query with the
 * provisioning SoftAP address. This makes the OS captive-portal check open the
 * web UI automatically. Safe to call more than once; packets are dropped while
 * the SoftAP is inactive.
 */
void dns_hijack_start(void);

#ifdef __cplusplus
}
#endif
