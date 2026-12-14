#ifndef LEASE_AUTH_H
#define LEASE_AUTH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_CREDENTIAL_SECRET_SIZE 32u
#define LS_CREDENTIAL_MAX_ENTRIES 4096u
#define LS_AUTH_NONCE_SIZE 32u
#define LS_AUTH_PROOF_SIZE 32u

enum ls_permission {
  LS_PERMISSION_ROBOT_OPS = 1u << 0,
  LS_PERMISSION_SYSINFO = 1u << 1
};

typedef struct {
  uint32_t robot_id;
  uint32_t key_id;
  uint32_t permissions;
  uint64_t valid_until_epoch;
  uint8_t secret[LS_CREDENTIAL_SECRET_SIZE];
} ls_credential;

int ls_load_credentials_file(const char *path, ls_credential **entries,
                             size_t *entry_count);
int ls_select_credential(const ls_credential *entries, size_t entry_count,
                         uint32_t robot_id, uint32_t required_permissions,
                         ls_credential *selected);
int ls_load_credential_for_id(const char *path, uint32_t robot_id,
                              uint32_t required_permissions,
                              ls_credential *selected);
void ls_free_credentials(ls_credential *entries, size_t entry_count);
void ls_clear_credential(ls_credential *credential);

int ls_secure_random(uint8_t *buffer, size_t length);
int ls_hmac_sha256(const uint8_t *key, size_t key_length,
                   const uint8_t *message, size_t message_length,
                   uint8_t output[LS_AUTH_PROOF_SIZE]);
int ls_auth_client_proof(const ls_credential *credential,
                         const uint8_t client_nonce[LS_AUTH_NONCE_SIZE],
                         const uint8_t server_nonce[LS_AUTH_NONCE_SIZE],
                         uint8_t proof[LS_AUTH_PROOF_SIZE]);
int ls_auth_server_proof(const ls_credential *credential,
                         const uint8_t client_nonce[LS_AUTH_NONCE_SIZE],
                         const uint8_t server_nonce[LS_AUTH_NONCE_SIZE],
                         uint8_t proof[LS_AUTH_PROOF_SIZE]);
int ls_constant_time_equal(const uint8_t *left, const uint8_t *right,
                           size_t length);
int ls_client_authenticate(int fd, const ls_credential *credential,
                           int timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
