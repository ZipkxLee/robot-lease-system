#define _POSIX_C_SOURCE 200809L
#include "lease/auth.h"

#include "lease/protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int parse_u32(const char *text, uint32_t *value) {
  if (!text || !*text || *text == '-') return -1;
  errno = 0;
  char *end = NULL;
  unsigned long parsed = strtoul(text, &end, 10);
  if (errno || !end || *end != '\0' || parsed > UINT32_MAX) return -1;
  *value = (uint32_t)parsed;
  return 0;
}

static int parse_u64(const char *text, uint64_t *value) {
  if (!text || !*text || *text == '-') return -1;
  errno = 0;
  char *end = NULL;
  unsigned long long parsed = strtoull(text, &end, 10);
  if (errno || !end || *end != '\0') return -1;
  *value = (uint64_t)parsed;
  return 0;
}

static int decode_secret(const char *text, uint8_t secret[LS_CREDENTIAL_SECRET_SIZE]) {
  if (!text || strlen(text) != LS_CREDENTIAL_SECRET_SIZE * 2u) return -1;
  for (size_t i = 0; i < LS_CREDENTIAL_SECRET_SIZE; ++i) {
    const unsigned char high = (unsigned char)text[i * 2];
    const unsigned char low = (unsigned char)text[i * 2 + 1];
    if (!isxdigit(high) || !isxdigit(low)) return -1;
    const unsigned char high_value =
        (unsigned char)(isdigit(high) ? high - '0' : tolower(high) - 'a' + 10);
    const unsigned char low_value =
        (unsigned char)(isdigit(low) ? low - '0' : tolower(low) - 'a' + 10);
    secret[i] = (uint8_t)((high_value << 4) | low_value);
  }
  return 0;
}

void ls_clear_credential(ls_credential *credential) {
  if (credential) OPENSSL_cleanse(credential, sizeof(*credential));
}

void ls_free_credentials(ls_credential *entries, size_t entry_count) {
  if (!entries) return;
  OPENSSL_cleanse(entries, entry_count * sizeof(*entries));
  free(entries);
}

int ls_load_credentials_file(const char *path, ls_credential **entries,
                             size_t *entry_count) {
  if (!path || !*path || !entries || !entry_count) {
    errno = EINVAL;
    return -1;
  }
  *entries = NULL;
  *entry_count = 0;

  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return -1;
  struct stat file_status;
  if (fstat(fd, &file_status) != 0) {
    const int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return -1;
  }
  if (!S_ISREG(file_status.st_mode) || file_status.st_uid != geteuid() ||
      (file_status.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
    close(fd);
    errno = EACCES;
    return -1;
  }

  FILE *file = fdopen(fd, "r");
  if (!file) {
    close(fd);
    return -1;
  }
  size_t capacity = 16;
  ls_credential *loaded = calloc(capacity, sizeof(*loaded));
  if (!loaded) {
    fclose(file);
    return -1;
  }

  char line[512];
  int result = 0;
  while (fgets(line, sizeof(line), file)) {
    const size_t line_length = strlen(line);
    if (line_length == sizeof(line) - 1 && line[line_length - 1] != '\n' &&
        !feof(file)) {
      errno = EINVAL;
      result = -1;
      break;
    }
    char *cursor = line;
    while (isspace((unsigned char)*cursor)) ++cursor;
    if (!*cursor || *cursor == '#') continue;

    char *save = NULL;
    char *fields[5];
    size_t field_count = 0;
    for (char *field = strtok_r(cursor, " \t\r\n", &save); field;
         field = strtok_r(NULL, " \t\r\n", &save)) {
      if (field_count == sizeof(fields) / sizeof(fields[0])) {
        field_count = 0;
        break;
      }
      fields[field_count++] = field;
    }
    ls_credential credential = {0};
    if (field_count != 5 || parse_u32(fields[0], &credential.robot_id) != 0 ||
        parse_u32(fields[1], &credential.key_id) != 0 ||
        parse_u32(fields[2], &credential.permissions) != 0 ||
        parse_u64(fields[3], &credential.valid_until_epoch) != 0 ||
        !credential.robot_id || !credential.key_id ||
        !credential.permissions ||
        (credential.permissions & ~(LS_PERMISSION_ROBOT_OPS |
                                    LS_PERMISSION_SYSINFO)) != 0 ||
        decode_secret(fields[4], credential.secret) != 0) {
      ls_clear_credential(&credential);
      errno = EINVAL;
      result = -1;
      break;
    }
    for (size_t i = 0; i < *entry_count; ++i) {
      if (loaded[i].robot_id == credential.robot_id &&
          loaded[i].key_id == credential.key_id) {
        result = -1;
        errno = EEXIST;
        break;
      }
    }
    if (result != 0) {
      ls_clear_credential(&credential);
      break;
    }
    if (*entry_count >= LS_CREDENTIAL_MAX_ENTRIES) {
      ls_clear_credential(&credential);
      errno = E2BIG;
      result = -1;
      break;
    }
    if (*entry_count == capacity) {
      const size_t next_capacity = capacity * 2;
      ls_credential *expanded =
          realloc(loaded, next_capacity * sizeof(*loaded));
      if (!expanded) {
        ls_clear_credential(&credential);
        result = -1;
        break;
      }
      loaded = expanded;
      memset(loaded + capacity, 0,
             (next_capacity - capacity) * sizeof(*loaded));
      capacity = next_capacity;
    }
    loaded[(*entry_count)++] = credential;
    ls_clear_credential(&credential);
  }
  if (result == 0 && ferror(file)) result = -1;
  const int saved_errno = errno;
  fclose(file);
  if (result != 0 || *entry_count == 0) {
    if (result == 0) errno = EINVAL;
    else errno = saved_errno;
    ls_free_credentials(loaded, *entry_count);
    *entry_count = 0;
    return -1;
  }
  *entries = loaded;
  return 0;
}

int ls_select_credential(const ls_credential *entries, size_t entry_count,
                         uint32_t robot_id, uint32_t required_permissions,
                         ls_credential *selected) {
  if (!entries || !entry_count || !robot_id || !selected) {
    errno = EINVAL;
    return -1;
  }
  const uint64_t now = (uint64_t)time(NULL);
  const ls_credential *best = NULL;
  for (size_t i = 0; i < entry_count; ++i) {
    const ls_credential *entry = &entries[i];
    if (entry->robot_id != robot_id ||
        (entry->permissions & required_permissions) != required_permissions ||
        (entry->valid_until_epoch != 0 && entry->valid_until_epoch < now)) {
      continue;
    }
    if (!best || entry->key_id > best->key_id) best = entry;
  }
  if (!best) {
    errno = ENOENT;
    return -1;
  }
  *selected = *best;
  return 0;
}

int ls_load_credential_for_id(const char *path, uint32_t robot_id,
                              uint32_t required_permissions,
                              ls_credential *selected) {
  ls_credential *entries = NULL;
  size_t entry_count = 0;
  if (ls_load_credentials_file(path, &entries, &entry_count) != 0) return -1;
  const int result = ls_select_credential(entries, entry_count, robot_id,
                                          required_permissions, selected);
  ls_free_credentials(entries, entry_count);
  return result;
}

int ls_secure_random(uint8_t *buffer, size_t length) {
  if (!buffer || length > INT_MAX) {
    errno = EINVAL;
    return -1;
  }
  return RAND_bytes(buffer, (int)length) == 1 ? 0 : -1;
}

int ls_hmac_sha256(const uint8_t *key, size_t key_length,
                   const uint8_t *message, size_t message_length,
                   uint8_t output[LS_AUTH_PROOF_SIZE]) {
  if (!key || !key_length || (!message && message_length) || !output ||
      key_length > INT_MAX) {
    errno = EINVAL;
    return -1;
  }
  unsigned int output_length = 0;
  if (!HMAC(EVP_sha256(), key, (int)key_length, message, message_length,
            output, &output_length) ||
      output_length != LS_AUTH_PROOF_SIZE) {
    errno = EIO;
    return -1;
  }
  return 0;
}

static int auth_proof(const ls_credential *credential, const char *label,
                      const uint8_t client_nonce[LS_AUTH_NONCE_SIZE],
                      const uint8_t server_nonce[LS_AUTH_NONCE_SIZE],
                      uint8_t proof[LS_AUTH_PROOF_SIZE]) {
  if (!credential || !label || !client_nonce || !server_nonce || !proof) {
    errno = EINVAL;
    return -1;
  }
  uint8_t transcript[64 + 64];
  const size_t label_length = strlen(label);
  if (label_length + 8 + LS_AUTH_NONCE_SIZE * 2 > sizeof(transcript)) {
    errno = EOVERFLOW;
    return -1;
  }
  memcpy(transcript, label, label_length);
  ls_put_u32(transcript + label_length, credential->robot_id);
  ls_put_u32(transcript + label_length + 4, credential->key_id);
  memcpy(transcript + label_length + 8, client_nonce, LS_AUTH_NONCE_SIZE);
  memcpy(transcript + label_length + 8 + LS_AUTH_NONCE_SIZE, server_nonce,
         LS_AUTH_NONCE_SIZE);
  const size_t transcript_length = label_length + 8 + LS_AUTH_NONCE_SIZE * 2;
  const int result = ls_hmac_sha256(
      credential->secret, sizeof(credential->secret), transcript,
      transcript_length, proof);
  OPENSSL_cleanse(transcript, sizeof(transcript));
  return result;
}

int ls_auth_client_proof(const ls_credential *credential,
                         const uint8_t client_nonce[LS_AUTH_NONCE_SIZE],
                         const uint8_t server_nonce[LS_AUTH_NONCE_SIZE],
                         uint8_t proof[LS_AUTH_PROOF_SIZE]) {
  return auth_proof(credential, "LSv1 HMAC client auth v1", client_nonce,
                    server_nonce, proof);
}

int ls_auth_server_proof(const ls_credential *credential,
                         const uint8_t client_nonce[LS_AUTH_NONCE_SIZE],
                         const uint8_t server_nonce[LS_AUTH_NONCE_SIZE],
                         uint8_t proof[LS_AUTH_PROOF_SIZE]) {
  return auth_proof(credential, "LSv1 HMAC server auth v1", client_nonce,
                    server_nonce, proof);
}

int ls_constant_time_equal(const uint8_t *left, const uint8_t *right,
                           size_t length) {
  if (!left || !right) return 0;
  return CRYPTO_memcmp(left, right, length) == 0;
}

static int validate_auth_reply(const ls_packet *reply, uint32_t request_id,
                               uint32_t required_length) {
  return reply->opcode == LS_OP_AUTH &&
         (reply->flags & 1u) != 0 &&
         reply->request_id == request_id &&
         reply->payload_len == required_length &&
         ls_get_u32(reply->payload) == LS_STATUS_OK;
}

int ls_client_authenticate(int fd, const ls_credential *credential,
                           int timeout_ms) {
  if (fd < 0 || !credential || !credential->robot_id || !credential->key_id ||
      timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  uint8_t client_nonce[LS_AUTH_NONCE_SIZE] = {0};
  uint8_t server_nonce[LS_AUTH_NONCE_SIZE] = {0};
  uint8_t proof[LS_AUTH_PROOF_SIZE] = {0};
  uint8_t body[8 + LS_AUTH_NONCE_SIZE];
  ls_packet *reply = calloc(1, sizeof(*reply));
  if (!reply) return -1;

  int result = -1;
  if (ls_secure_random(client_nonce, sizeof(client_nonce)) != 0) goto cleanup;
  ls_put_u32(body, credential->robot_id);
  ls_put_u32(body + 4, credential->key_id);
  memcpy(body + 8, client_nonce, sizeof(client_nonce));
  if (ls_send_packet(fd, LS_OP_AUTH, 0, 1, body, sizeof(body), timeout_ms) != 0 ||
      ls_recv_packet(fd, reply, timeout_ms) != 0 ||
      !validate_auth_reply(reply, 1, 4 + LS_AUTH_NONCE_SIZE)) {
    goto cleanup;
  }
  memcpy(server_nonce, reply->payload + 4, sizeof(server_nonce));
  if (ls_auth_client_proof(credential, client_nonce, server_nonce, proof) != 0) {
    goto cleanup;
  }
  ls_put_u32(body, credential->robot_id);
  ls_put_u32(body + 4, credential->key_id);
  memcpy(body + 8, proof, sizeof(proof));
  if (ls_send_packet(fd, LS_OP_AUTH, 0, 2, body, sizeof(body), timeout_ms) != 0 ||
      ls_recv_packet(fd, reply, timeout_ms) != 0 ||
      !validate_auth_reply(reply, 2, 4 + LS_AUTH_PROOF_SIZE)) {
    goto cleanup;
  }
  if (ls_auth_server_proof(credential, client_nonce, server_nonce, proof) != 0 ||
      !ls_constant_time_equal(proof, reply->payload + 4, sizeof(proof))) {
    errno = EACCES;
    goto cleanup;
  }
  result = 0;

cleanup:
  OPENSSL_cleanse(body, sizeof(body));
  OPENSSL_cleanse(client_nonce, sizeof(client_nonce));
  OPENSSL_cleanse(server_nonce, sizeof(server_nonce));
  OPENSSL_cleanse(proof, sizeof(proof));
  OPENSSL_cleanse(reply, sizeof(*reply));
  free(reply);
  return result;
}
