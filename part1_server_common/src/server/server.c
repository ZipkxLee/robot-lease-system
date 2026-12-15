#define _GNU_SOURCE
#include "lease/auth.h"
#include "lease/log.h"
#include "lease/protocol.h"
#include "lease/socket.h"
#include "lease/tls.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <openssl/crypto.h>

#define SERVER_PORT_DEFAULT "17077"
#define MAX_ROBOTS 512
#define CHARGER_COUNT LS_CHARGER_COUNT
#define CORRIDOR_COUNT LS_CORRIDOR_COUNT
#define RESOURCE_COUNT LS_RESOURCE_COUNT
#define DEMO_CHARGER_SLOT (CHARGER_COUNT + CORRIDOR_COUNT * LS_CORRIDOR_CAPACITY)
#define DEMO_CORRIDOR_SLOT (DEMO_CHARGER_SLOT + 1u)
#define LEASE_SLOT_COUNT (DEMO_CORRIDOR_SLOT + LS_CORRIDOR_CAPACITY)
#define MAX_CHILDREN 2048
#define REQUEST_TIMEOUT_MS LS_DEFAULT_TIMEOUT_MS
#define RESPONSE_FLAG 1u
#define MIN_TTL_SEC 2u
#define MAX_TTL_SEC 30u

typedef struct {
  uint32_t owner_id;
  uint64_t lease_id;
  uint64_t expires_at_ms;
} shared_lease;

typedef struct {
  uint32_t robot_id;
  uint8_t battery;
  uint8_t active;
  uint8_t connected;
  uint8_t power_state;
  uint16_t connection_count;
  uint8_t resource_type;
  uint8_t resource_index;
  float x;
  float y;
  uint64_t lease_id;
  uint64_t last_seen_ms;
} shared_robot;

typedef struct {
  pthread_mutex_t mutex;
  uint64_t total_requests;
  uint64_t next_lease_id;
  size_t credential_count;
  ls_credential credentials[LS_CREDENTIAL_MAX_ENTRIES];
  shared_lease leases[LEASE_SLOT_COUNT];
  shared_robot robots[MAX_ROBOTS];
} shared_state;

static volatile sig_atomic_t shutting_down = 0;
static volatile sig_atomic_t credentials_reload_requested = 0;
static int listener_fd = -1;
static int audit_fd = -1;
static shared_state *state;
static pid_t children[MAX_CHILDREN];
static size_t child_count;
static const char *credentials_path;

static void audit_event(const char *event, uint32_t robot_id, uint32_t key_id,
                        uint8_t opcode, uint32_t status,
                        uint8_t resource_type, uint8_t resource_index) {
  if (audit_fd < 0 || !event) return;
  struct timespec now;
  struct tm utc;
  if (clock_gettime(CLOCK_REALTIME, &now) != 0 ||
      !gmtime_r(&now.tv_sec, &utc)) {
    return;
  }
  char timestamp[32];
  if (strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S", &utc) == 0) {
    return;
  }
  char line[384];
  const int length = snprintf(
      line, sizeof(line),
      "{\"time\":\"%s.%09ldZ\",\"event\":\"%s\",\"pid\":%ld,"
      "\"robot_id\":%u,\"key_id\":%u,\"opcode\":%u,\"status\":%u,"
      "\"resource_type\":%u,\"resource_index\":%u}\n",
      timestamp, now.tv_nsec, event, (long)getpid(), robot_id, key_id,
      opcode, status, resource_type, resource_index);
  if (length <= 0 || (size_t)length >= sizeof(line)) return;
  size_t offset = 0;
  while (offset < (size_t)length) {
    const ssize_t written = write(audit_fd, line + offset,
                                  (size_t)length - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) {
      LS_WARN("audit log write failed: %s", strerror(errno));
      return;
    }
    offset += (size_t)written;
  }
}

static uint64_t monotonic_ms(void) {
  struct timespec now;
  (void)clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static void on_signal(int signal_number) {
  if (signal_number == SIGHUP) {
    credentials_reload_requested = 1;
    return;
  }
  shutting_down = 1;
  if (listener_fd >= 0) close(listener_fd);
  listener_fd = -1;
}

static int lock_state(void) {
  int result = pthread_mutex_lock(&state->mutex);
  if (result == EOWNERDEAD) {
    memset(state->leases, 0, sizeof(state->leases));
    for (size_t i = 0; i < MAX_ROBOTS; ++i) {
      state->robots[i].active = 0;
      state->robots[i].connected = 0;
      state->robots[i].connection_count = 0;
      state->robots[i].lease_id = 0;
    }
    result = pthread_mutex_consistent(&state->mutex);
  }
  if (result != 0) {
    errno = result;
    return -1;
  }
  return 0;
}

static void unlock_state(void) {
  (void)pthread_mutex_unlock(&state->mutex);
}

static void expire_leases_locked(uint64_t now) {
  for (size_t i = 0; i < LEASE_SLOT_COUNT; ++i) {
    if (state->leases[i].owner_id && state->leases[i].expires_at_ms <= now) {
      uint32_t owner = state->leases[i].owner_id;
      memset(&state->leases[i], 0, sizeof(state->leases[i]));
      for (size_t j = 0; j < MAX_ROBOTS; ++j) {
        if (state->robots[j].robot_id == owner) {
          state->robots[j].active = 0;
          state->robots[j].lease_id = 0;
          break;
        }
      }
    }
  }
}

static int resource_slot(uint8_t type, uint8_t index) {
  if (type == 1) {
    if (index == LS_DEMO_CHARGER_INDEX) return (int)DEMO_CHARGER_SLOT;
    return index < CHARGER_COUNT ? index : -1;
  }
  if (type == 2) {
    if (index == LS_DEMO_CORRIDOR_INDEX) return (int)DEMO_CORRIDOR_SLOT;
    return index < CORRIDOR_COUNT
        ? (int)CHARGER_COUNT + (int)index * (int)LS_CORRIDOR_CAPACITY : -1;
  }
  return -1;
}

static int is_demo_resource(uint8_t type, uint8_t index) {
  return (type == 1 && index == LS_DEMO_CHARGER_INDEX) ||
         (type == 2 && index == LS_DEMO_CORRIDOR_INDEX);
}

static size_t resource_capacity(uint8_t type, uint8_t index) {
  (void)index;
  return type == 1 ? 1u : LS_CORRIDOR_CAPACITY;
}

static shared_robot *robot_slot_locked(uint32_t robot_id, int create) {
  shared_robot *empty = NULL;
  shared_robot *oldest_idle = NULL;
  for (size_t i = 0; i < MAX_ROBOTS; ++i) {
    if (state->robots[i].robot_id == robot_id) return &state->robots[i];
    if (state->robots[i].robot_id == 0 && !empty) empty = &state->robots[i];
    if (!state->robots[i].active && !state->robots[i].connected &&
        (!oldest_idle || state->robots[i].last_seen_ms < oldest_idle->last_seen_ms)) {
      oldest_idle = &state->robots[i];
    }
  }
  if (create && (empty || oldest_idle)) {
    shared_robot *slot = empty ? empty : oldest_idle;
    memset(slot, 0, sizeof(*slot));
    slot->robot_id = robot_id;
    slot->battery = 100;
    slot->last_seen_ms = monotonic_ms();
    return slot;
  }
  return NULL;
}

static void set_robot_connected(uint32_t robot_id, int connected) {
  if (lock_state() != 0) return;
  shared_robot *robot = robot_slot_locked(robot_id, connected);
  if (robot) {
    if (connected) {
      if (robot->connection_count < UINT16_MAX) ++robot->connection_count;
    } else if (robot->connection_count > 0) {
      --robot->connection_count;
    }
    robot->connected = robot->connection_count > 0;
    robot->last_seen_ms = monotonic_ms();
  }
  unlock_state();
}

static int respond(int fd, uint8_t opcode, uint32_t request_id,
                   const uint8_t *payload, uint32_t payload_len) {
  return ls_send_packet(fd, opcode, RESPONSE_FLAG, request_id, payload,
                        payload_len, REQUEST_TIMEOUT_MS);
}

static int send_status(int fd, uint8_t opcode, uint32_t request_id,
                       enum ls_status status) {
  uint8_t body[4];
  ls_put_u32(body, (uint32_t)status);
  return respond(fd, opcode, request_id, body, sizeof(body));
}

static int reload_credentials(void) {
  ls_credential *credentials = NULL;
  size_t credential_count = 0;
  if (ls_load_credentials_file(credentials_path, &credentials,
                               &credential_count) != 0) {
    audit_event("credentials.reload_failed", 0, 0, LS_OP_AUTH,
                (uint32_t)errno, 0, 0);
    LS_WARN("could not load credentials file: %s", strerror(errno));
    return -1;
  }
  if (lock_state() != 0) {
    ls_free_credentials(credentials, credential_count);
    return -1;
  }
  OPENSSL_cleanse(state->credentials, sizeof(state->credentials));
  memcpy(state->credentials, credentials,
         credential_count * sizeof(*credentials));
  state->credential_count = credential_count;
  unlock_state();
  ls_free_credentials(credentials, credential_count);
  audit_event("credentials.reloaded", 0, 0, LS_OP_AUTH,
              (uint32_t)credential_count, 0, 0);
  LS_INFO("loaded %zu robot credentials", credential_count);
  return 0;
}

static int open_audit_log(void) {
  const char *path = getenv("LEASE_AUDIT_LOG");
  if (!path || !*path) {
    errno = EINVAL;
    return -1;
  }
  int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                S_IRUSR | S_IWUSR);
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
  audit_fd = fd;
  return 0;
}

static int lookup_credential(uint32_t robot_id, uint32_t key_id,
                             ls_credential *credential) {
  if (lock_state() != 0) return -1;
  const uint64_t now = (uint64_t)time(NULL);
  int found = 0;
  for (size_t i = 0; i < state->credential_count; ++i) {
    const ls_credential *candidate = &state->credentials[i];
    if (candidate->robot_id == robot_id && candidate->key_id == key_id &&
        (candidate->valid_until_epoch == 0 ||
         candidate->valid_until_epoch >= now)) {
      *credential = *candidate;
      found = 1;
      break;
    }
  }
  unlock_state();
  return found;
}

static void count_request(void) {
  if (lock_state() == 0) {
    ++state->total_requests;
    unlock_state();
  }
}

static int handle_auth(int fd, ls_packet *packet, uint32_t *robot_id,
                       uint32_t *key_id, uint32_t *permissions,
                       ls_credential *authenticated_credential,
                       int *authenticated) {
  const uint32_t first_request_id = packet->request_id;
  if (packet->payload_len != 8 + LS_AUTH_NONCE_SIZE ||
      packet->opcode != LS_OP_AUTH) {
    audit_event("auth.malformed", 0, 0, LS_OP_AUTH, LS_STATUS_INVALID, 0, 0);
    return send_status(fd, LS_OP_AUTH, first_request_id, LS_STATUS_INVALID);
  }
  const uint32_t requested_robot_id = ls_get_u32(packet->payload);
  const uint32_t requested_key_id = ls_get_u32(packet->payload + 4);
  uint8_t client_nonce[LS_AUTH_NONCE_SIZE];
  uint8_t server_nonce[LS_AUTH_NONCE_SIZE] = {0};
  uint8_t expected_proof[LS_AUTH_PROOF_SIZE] = {0};
  uint8_t response_body[4 + LS_AUTH_NONCE_SIZE];
  ls_credential credential = {0};
  ls_credential dummy = {
      .robot_id = requested_robot_id,
      .key_id = requested_key_id
  };
  memcpy(client_nonce, packet->payload + 8, sizeof(client_nonce));
  const int credential_found =
      requested_robot_id != 0 && requested_key_id != 0 &&
      lookup_credential(requested_robot_id, requested_key_id, &credential) == 1;
  if (ls_secure_random(server_nonce, sizeof(server_nonce)) != 0) {
    ls_clear_credential(&credential);
    return send_status(fd, LS_OP_AUTH, first_request_id, LS_STATUS_INTERNAL);
  }
  ls_put_u32(response_body, LS_STATUS_OK);
  memcpy(response_body + 4, server_nonce, sizeof(server_nonce));
  if (respond(fd, LS_OP_AUTH, first_request_id, response_body,
              sizeof(response_body)) != 0) {
    ls_clear_credential(&credential);
    OPENSSL_cleanse(client_nonce, sizeof(client_nonce));
    OPENSSL_cleanse(server_nonce, sizeof(server_nonce));
    OPENSSL_cleanse(response_body, sizeof(response_body));
    return -1;
  }
  if (ls_recv_packet(fd, packet, REQUEST_TIMEOUT_MS) != 0) {
    ls_clear_credential(&credential);
    OPENSSL_cleanse(client_nonce, sizeof(client_nonce));
    OPENSSL_cleanse(server_nonce, sizeof(server_nonce));
    OPENSSL_cleanse(response_body, sizeof(response_body));
    return -1;
  }
  count_request();
  const int proof_packet_valid =
      packet->opcode == LS_OP_AUTH &&
      packet->request_id == first_request_id + 1u &&
      packet->payload_len == 8 + LS_AUTH_PROOF_SIZE &&
      ls_get_u32(packet->payload) == requested_robot_id &&
      ls_get_u32(packet->payload + 4) == requested_key_id;
  const ls_credential *proof_credential =
      credential_found ? &credential : &dummy;
  const int proof_calculated =
      ls_auth_client_proof(proof_credential, client_nonce, server_nonce,
                           expected_proof) == 0;
  const int proof_matches =
      proof_packet_valid && proof_calculated &&
      ls_constant_time_equal(expected_proof, packet->payload + 8,
                            sizeof(expected_proof));
  if (!credential_found || !proof_matches) {
    audit_event("auth.failed", requested_robot_id, requested_key_id,
                LS_OP_AUTH, LS_STATUS_UNAUTHENTICATED, 0, 0);
    const int result = send_status(fd, LS_OP_AUTH, packet->request_id,
                                   LS_STATUS_UNAUTHENTICATED);
    ls_clear_credential(&credential);
    ls_clear_credential(&dummy);
    OPENSSL_cleanse(client_nonce, sizeof(client_nonce));
    OPENSSL_cleanse(server_nonce, sizeof(server_nonce));
    OPENSSL_cleanse(expected_proof, sizeof(expected_proof));
    OPENSSL_cleanse(response_body, sizeof(response_body));
    return result;
  }

  uint8_t final_body[4 + LS_AUTH_PROOF_SIZE];
  ls_put_u32(final_body, LS_STATUS_OK);
  if (ls_auth_server_proof(&credential, client_nonce, server_nonce,
                           final_body + 4) != 0) {
    ls_clear_credential(&credential);
    return send_status(fd, LS_OP_AUTH, packet->request_id, LS_STATUS_INTERNAL);
  }
  const int result = respond(fd, LS_OP_AUTH, packet->request_id, final_body,
                             sizeof(final_body));
  if (result == 0) {
    *robot_id = requested_robot_id;
    *key_id = requested_key_id;
    *permissions = credential.permissions;
    *authenticated_credential = credential;
    *authenticated = 1;
    audit_event("auth.succeeded", requested_robot_id, requested_key_id,
                LS_OP_AUTH, LS_STATUS_OK, 0, 0);
  }
  ls_clear_credential(&credential);
  ls_clear_credential(&dummy);
  OPENSSL_cleanse(client_nonce, sizeof(client_nonce));
  OPENSSL_cleanse(server_nonce, sizeof(server_nonce));
  OPENSSL_cleanse(expected_proof, sizeof(expected_proof));
  OPENSSL_cleanse(final_body, sizeof(final_body));
  OPENSSL_cleanse(response_body, sizeof(response_body));
  return result;
}

static int handle_request(int fd, const ls_packet *packet, uint32_t robot_id,
                          uint32_t key_id) {
  if (packet->payload_len != 4) {
    uint8_t body[20] = {0};
    ls_put_u32(body, LS_STATUS_INVALID);
    audit_event("lease.request", robot_id, key_id, packet->opcode,
                LS_STATUS_INVALID, 0, 0);
    return respond(fd, packet->opcode, packet->request_id, body, sizeof(body));
  }
  uint8_t type = packet->payload[0];
  uint8_t index = packet->payload[1];
  uint16_t ttl = ls_get_u16(packet->payload + 2);
  int slot = resource_slot(type, index);
  if (slot < 0 || ttl < MIN_TTL_SEC || ttl > MAX_TTL_SEC) {
    uint8_t body[20] = {0};
    ls_put_u32(body, LS_STATUS_INVALID);
    audit_event("lease.request", robot_id, key_id, packet->opcode,
                LS_STATUS_INVALID, type, index);
    return respond(fd, packet->opcode, packet->request_id, body, sizeof(body));
  }
  const int test_identity =
      robot_id >= LS_DEMO_TEST_ID_FIRST && robot_id <= LS_DEMO_TEST_ID_LAST;
  if ((is_demo_resource(type, index) && robot_id != LS_DEMO_ROBOT_ID &&
       !test_identity) || (!is_demo_resource(type, index) && test_identity)) {
    uint8_t body[20] = {0};
    ls_put_u32(body, LS_STATUS_FORBIDDEN);
    audit_event("lease.request", robot_id, key_id, packet->opcode,
                LS_STATUS_FORBIDDEN, type, index);
    return respond(fd, packet->opcode, packet->request_id, body, sizeof(body));
  }
  if (lock_state() != 0) {
    audit_event("lease.request", robot_id, key_id, packet->opcode,
                LS_STATUS_INTERNAL, type, index);
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INTERNAL);
  }
  uint64_t now = monotonic_ms();
  expire_leases_locked(now);
  const size_t capacity = resource_capacity(type, index);
  shared_lease *lease = NULL;
  enum ls_status result = LS_STATUS_BUSY;
  uint64_t lease_id = 0;
  uint64_t expiry = 0;
  int holds_other_resource = 0;
  for (size_t i = 0; i < LEASE_SLOT_COUNT; ++i) {
    if (state->leases[i].owner_id != robot_id) continue;
    if (i < (size_t)slot || i >= (size_t)slot + capacity) {
      holds_other_resource = 1;
      break;
    }
    lease = &state->leases[i];
  }
  if (!lease) {
    for (size_t i = 0; i < capacity; ++i) {
      if (state->leases[(size_t)slot + i].owner_id == 0) {
        lease = &state->leases[(size_t)slot + i];
        break;
      }
    }
  }
  if (!holds_other_resource && lease &&
      (lease->owner_id == 0 || lease->owner_id == robot_id)) {
    if (lease->owner_id == 0) {
      lease->owner_id = robot_id;
      lease->lease_id = ++state->next_lease_id;
      if (lease->lease_id == 0) lease->lease_id = ++state->next_lease_id;
    }
    lease->expires_at_ms = now + (uint64_t)ttl * 1000u;
    result = LS_STATUS_OK;
    lease_id = lease->lease_id;
    expiry = lease->expires_at_ms;
    shared_robot *robot = robot_slot_locked(robot_id, 1);
    if (robot) {
      robot->active = 1;
      robot->resource_type = type;
      robot->resource_index = index;
      robot->lease_id = lease->lease_id;
      robot->last_seen_ms = now;
    } else {
      result = LS_STATUS_INTERNAL;
      memset(lease, 0, sizeof(*lease));
    }
  }
  unlock_state();
  audit_event("lease.request", robot_id, key_id, packet->opcode, result,
              type, index);
  uint8_t body[20];
  ls_put_u32(body, (uint32_t)result);
  ls_put_u64(body + 4, lease_id);
  ls_put_u64(body + 12, expiry);
  return respond(fd, packet->opcode, packet->request_id, body, sizeof(body));
}

static int handle_lease_update(int fd, const ls_packet *packet,
                               uint32_t robot_id, uint32_t key_id,
                               int release) {
  if (packet->payload_len != (release ? 8u : 10u)) {
    audit_event(release ? "lease.release" : "lease.renew", robot_id, key_id,
                packet->opcode, LS_STATUS_INVALID, 0, 0);
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
  }
  uint64_t lease_id = ls_get_u64(packet->payload);
  uint16_t ttl = release ? 0 : ls_get_u16(packet->payload + 8);
  if (!release && (ttl < MIN_TTL_SEC || ttl > MAX_TTL_SEC)) {
    audit_event("lease.renew", robot_id, key_id, packet->opcode,
                LS_STATUS_INVALID, 0, 0);
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
  }
  if (lock_state() != 0) {
    audit_event(release ? "lease.release" : "lease.renew", robot_id, key_id,
                packet->opcode, LS_STATUS_INTERNAL, 0, 0);
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INTERNAL);
  }
  expire_leases_locked(monotonic_ms());
  enum ls_status result = LS_STATUS_NOT_OWNER;
  uint64_t expiry = 0;
  uint8_t resource_type = 0;
  uint8_t resource_index = 0;
  for (size_t i = 0; i < LEASE_SLOT_COUNT; ++i) {
    shared_lease *lease = &state->leases[i];
    if (lease->lease_id == lease_id && lease->owner_id == robot_id && lease_id != 0) {
      result = LS_STATUS_OK;
      if (i == DEMO_CHARGER_SLOT) {
        resource_type = 1;
        resource_index = LS_DEMO_CHARGER_INDEX;
      } else if (i >= DEMO_CORRIDOR_SLOT) {
        resource_type = 2;
        resource_index = LS_DEMO_CORRIDOR_INDEX;
      } else {
        resource_type = i < CHARGER_COUNT ? 1 : 2;
        resource_index = i < CHARGER_COUNT
            ? (uint8_t)i
            : (uint8_t)((i - CHARGER_COUNT) / LS_CORRIDOR_CAPACITY);
      }
      if (release) {
        memset(lease, 0, sizeof(*lease));
        for (size_t j = 0; j < MAX_ROBOTS; ++j) {
          if (state->robots[j].robot_id == robot_id) {
            state->robots[j].active = 0;
            state->robots[j].lease_id = 0;
            state->robots[j].last_seen_ms = monotonic_ms();
            break;
          }
        }
      } else {
        expiry = monotonic_ms() + (uint64_t)ttl * 1000u;
        lease->expires_at_ms = expiry;
      }
      break;
    }
  }
  unlock_state();
  audit_event(release ? "lease.release" : "lease.renew", robot_id, key_id,
              packet->opcode, result, resource_type, resource_index);
  uint8_t body[12];
  ls_put_u32(body, (uint32_t)result);
  ls_put_u64(body + 4, expiry);
  return respond(fd, packet->opcode, packet->request_id, body,
                 release ? 4u : sizeof(body));
}

static int handle_status(int fd, const ls_packet *packet, uint32_t robot_id) {
  if (packet->payload_len != 16 || packet->payload[4] > 100 ||
      packet->payload[5] > LS_ROBOT_POWER_DEPLETED ||
      packet->payload[6] != 0 || packet->payload[7] != 0 ||
      ls_get_u32(packet->payload) != robot_id ||
      !isfinite(ls_get_f32(packet->payload + 8)) ||
      !isfinite(ls_get_f32(packet->payload + 12))) {
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
  }
  if (lock_state() != 0) {
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INTERNAL);
  }
  shared_robot *robot = robot_slot_locked(robot_id, 1);
  enum ls_status result = robot ? LS_STATUS_OK : LS_STATUS_INTERNAL;
  if (robot) {
    robot->battery = packet->payload[4];
    robot->power_state = packet->payload[5];
    robot->x = ls_get_f32(packet->payload + 8);
    robot->y = ls_get_f32(packet->payload + 12);
    robot->last_seen_ms = monotonic_ms();
  }
  unlock_state();
  return send_status(fd, packet->opcode, packet->request_id, result);
}

static int handle_sysinfo(int fd, const ls_packet *packet) {
  if (packet->payload_len != 0) {
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
  }
  uint8_t body[20 + MAX_ROBOTS * 32 + RESOURCE_COUNT * 16];
  if (lock_state() != 0) {
    return send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INTERNAL);
  }
  uint64_t now = monotonic_ms();
  expire_leases_locked(now);
  uint32_t robot_count = 0;
  uint32_t resource_count = RESOURCE_COUNT;
  ls_put_u32(body, LS_STATUS_OK);
  ls_put_u64(body + 12, state->total_requests);
  size_t cursor = 20;
  for (size_t i = 0; i < MAX_ROBOTS; ++i) {
    shared_robot *robot = &state->robots[i];
    if (!robot->robot_id) continue;
    uint64_t expires = 0;
    if (robot->active) {
      int slot = resource_slot(robot->resource_type, robot->resource_index);
      size_t capacity = resource_capacity(robot->resource_type, robot->resource_index);
      if (slot >= 0) {
        for (size_t j = 0; j < capacity; ++j) {
          shared_lease *lease = &state->leases[(size_t)slot + j];
          if (lease->owner_id == robot->robot_id &&
              lease->lease_id == robot->lease_id) {
            expires = lease->expires_at_ms;
            break;
          }
        }
      }
    }
    ls_put_u32(body + cursor, robot->robot_id);
    body[cursor + 4] = robot->battery;
    uint8_t robot_flags = robot->active ? LS_ROBOT_FLAG_LEASE_ACTIVE : 0;
    if (robot->connected) robot_flags |= LS_ROBOT_FLAG_CONNECTED;
    if (robot->power_state == LS_ROBOT_POWER_MANUAL_OFF) {
      robot_flags |= LS_ROBOT_FLAG_MANUAL_OFF;
    } else if (robot->power_state == LS_ROBOT_POWER_DEPLETED) {
      robot_flags |= LS_ROBOT_FLAG_DEPLETED;
    }
    body[cursor + 5] = robot_flags;
    body[cursor + 6] = robot->resource_type;
    body[cursor + 7] = robot->resource_index;
    ls_put_f32(body + cursor + 8, robot->x);
    ls_put_f32(body + cursor + 12, robot->y);
    ls_put_u64(body + cursor + 16, robot->active ? robot->lease_id : 0);
    ls_put_u64(body + cursor + 24, expires);
    cursor += 32;
    ++robot_count;
  }
  for (size_t i = 0; i < RESOURCE_COUNT; ++i) {
    const uint8_t type = (i < CHARGER_COUNT ||
                          i == CHARGER_COUNT + CORRIDOR_COUNT) ? 1 : 2;
    const uint8_t index = i < CHARGER_COUNT ? (uint8_t)i
        : i < CHARGER_COUNT + CORRIDOR_COUNT ? (uint8_t)(i - CHARGER_COUNT)
        : type == 1 ? LS_DEMO_CHARGER_INDEX : LS_DEMO_CORRIDOR_INDEX;
    const int slot = resource_slot(type, index);
    const size_t capacity = resource_capacity(type, index);
    shared_lease *lease = &state->leases[slot];
    for (size_t j = 0; j < capacity; ++j) {
      shared_lease *candidate = &state->leases[(size_t)slot + j];
      if (candidate->owner_id) {
        lease = candidate;
        break;
      }
    }
    body[cursor] = type;
    body[cursor + 1] = index;
    body[cursor + 2] = lease->owner_id != 0;
    body[cursor + 3] = 0;
    ls_put_u32(body + cursor + 4, lease->owner_id);
    ls_put_u64(body + cursor + 8,
               lease->expires_at_ms > now ? lease->expires_at_ms - now : 0);
    cursor += 16;
  }
  unlock_state();
  ls_put_u32(body + 4, robot_count);
  ls_put_u32(body + 8, resource_count);
  return respond(fd, packet->opcode, packet->request_id, body, (uint32_t)cursor);
}

static uint32_t required_permission(uint8_t opcode) {
  if (opcode == LS_OP_GET_SYSINFO) return LS_PERMISSION_SYSINFO;
  switch (opcode) {
    case LS_OP_REQUEST_LEASE:
    case LS_OP_RENEW_LEASE:
    case LS_OP_RELEASE_LEASE:
    case LS_OP_STATUS:
    case LS_OP_HEARTBEAT:
      return LS_PERMISSION_ROBOT_OPS;
    default:
      return 0;
  }
}

static void serve_client(int fd) {
  uint32_t robot_id = 0;
  uint32_t key_id = 0;
  uint32_t permissions = 0;
  ls_credential session_credential = {0};
  int authenticated = 0;
  ls_packet *packet = malloc(sizeof(*packet));
  if (!packet) return;
  while (!shutting_down && ls_recv_packet(fd, packet, REQUEST_TIMEOUT_MS) == 0) {
    if (lock_state() == 0) {
      ++state->total_requests;
      unlock_state();
    }
    if (!authenticated) {
      if (packet->opcode != LS_OP_AUTH ||
          handle_auth(fd, packet, &robot_id, &key_id, &permissions,
                      &session_credential, &authenticated) != 0 ||
          !authenticated) break;
      if (permissions & LS_PERMISSION_ROBOT_OPS) {
        set_robot_connected(robot_id, 1);
      }
      continue;
    }
    LS_DEBUG("request opcode=%u robot=%u id=%u",
             packet->opcode, robot_id, packet->request_id);
    ls_credential current_credential = {0};
    const int credential_current =
        lookup_credential(robot_id, key_id, &current_credential);
    if (credential_current != 1 ||
        current_credential.permissions != permissions ||
        !ls_constant_time_equal(current_credential.secret,
                                session_credential.secret,
                                LS_CREDENTIAL_SECRET_SIZE)) {
      audit_event("auth.revoked", robot_id, key_id, packet->opcode,
                  LS_STATUS_UNAUTHENTICATED, 0, 0);
      ls_clear_credential(&current_credential);
      (void)send_status(fd, packet->opcode, packet->request_id,
                        LS_STATUS_UNAUTHENTICATED);
      break;
    }
    ls_clear_credential(&current_credential);
    const uint32_t permission = required_permission(packet->opcode);
    if (!permission) {
      audit_event("request.invalid_opcode", robot_id, key_id, packet->opcode,
                  LS_STATUS_INVALID, 0, 0);
      if (send_status(fd, packet->opcode, packet->request_id,
                      LS_STATUS_INVALID) != 0) break;
      continue;
    }
    if ((permissions & permission) != permission) {
      audit_event("authorization.denied", robot_id, key_id, packet->opcode,
                  LS_STATUS_FORBIDDEN, 0, 0);
      if (send_status(fd, packet->opcode, packet->request_id,
                      LS_STATUS_FORBIDDEN) != 0) break;
      continue;
    }
    int result = 0;
    switch (packet->opcode) {
      case LS_OP_REQUEST_LEASE:
        result = handle_request(fd, packet, robot_id, key_id);
        break;
      case LS_OP_RENEW_LEASE:
        result = handle_lease_update(fd, packet, robot_id, key_id, 0);
        break;
      case LS_OP_RELEASE_LEASE:
        result = handle_lease_update(fd, packet, robot_id, key_id, 1);
        break;
      case LS_OP_STATUS:
        result = handle_status(fd, packet, robot_id);
        break;
      case LS_OP_HEARTBEAT:
        result = packet->payload_len == 0
            ? send_status(fd, packet->opcode, packet->request_id, LS_STATUS_OK)
            : send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
        break;
      case LS_OP_GET_SYSINFO:
        result = handle_sysinfo(fd, packet);
        break;
      default:
        result = send_status(fd, packet->opcode, packet->request_id, LS_STATUS_INVALID);
        break;
    }
    if (result != 0) break;
  }
  if (authenticated && (permissions & LS_PERMISSION_ROBOT_OPS)) {
    set_robot_connected(robot_id, 0);
  }
  ls_clear_credential(&session_credential);
  free(packet);
}

static void reap_children(int blocking) {
  for (size_t i = 0; i < child_count;) {
    int status;
    pid_t result = waitpid(children[i], &status, blocking ? 0 : WNOHANG);
    if (result == children[i] || (result < 0 && errno == ECHILD)) {
      children[i] = children[--child_count];
    } else {
      ++i;
    }
  }
}

int main(int argc, char **argv) {
  const char *port = argc > 1 ? argv[1] : SERVER_PORT_DEFAULT;
  credentials_path = getenv("LEASE_CREDENTIALS_FILE");
  if (!credentials_path || !*credentials_path) {
    fprintf(stderr, "LEASE_CREDENTIALS_FILE must name a protected credential file\n");
    return 2;
  }
  const char *tls_certificate = getenv("LEASE_TLS_CERT");
  const char *tls_private_key = getenv("LEASE_TLS_KEY");
  if (!tls_certificate || !*tls_certificate || !tls_private_key ||
      !*tls_private_key ||
      ls_tls_server_init(tls_certificate, tls_private_key) != 0) {
    fprintf(stderr, "TLS 1.3 requires LEASE_TLS_CERT and protected LEASE_TLS_KEY: %s\n",
            strerror(errno));
    return 2;
  }
  if (open_audit_log() != 0) {
    fprintf(stderr, "could not open protected LEASE_AUDIT_LOG: %s\n",
            strerror(errno));
    return 2;
  }
  const char *bind_address = getenv("LEASE_BIND");
  if (!bind_address || !*bind_address) bind_address = "127.0.0.1";
  state = mmap(NULL, sizeof(*state), PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (state == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  memset(state, 0, sizeof(*state));
  state->next_lease_id = (uint64_t)getpid() << 32;
  pthread_mutexattr_t mutex_attributes;
  int mutex_error = pthread_mutexattr_init(&mutex_attributes);
  const int mutex_attributes_initialized = mutex_error == 0;
  if (mutex_error == 0) {
    mutex_error = pthread_mutexattr_setpshared(&mutex_attributes, PTHREAD_PROCESS_SHARED);
  }
  if (mutex_error == 0) {
    mutex_error = pthread_mutexattr_setrobust(&mutex_attributes, PTHREAD_MUTEX_ROBUST);
  }
  if (mutex_error == 0) {
    mutex_error = pthread_mutex_init(&state->mutex, &mutex_attributes);
  }
  if (mutex_attributes_initialized) pthread_mutexattr_destroy(&mutex_attributes);
  if (mutex_error != 0) {
    errno = mutex_error;
    perror("pthread_mutex_init");
    munmap(state, sizeof(*state));
    close(audit_fd);
    return 1;
  }
  if (reload_credentials() != 0) {
    pthread_mutex_destroy(&state->mutex);
    munmap(state, sizeof(*state));
    close(audit_fd);
    return 2;
  }
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = on_signal;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, NULL);
  sigaction(SIGTERM, &action, NULL);
  sigaction(SIGHUP, &action, NULL);
  signal(SIGCHLD, SIG_DFL);

  listener_fd = ls_listen_tcp(bind_address, port, 256);
  if (listener_fd < 0) {
    perror("listen");
    pthread_mutex_destroy(&state->mutex);
    munmap(state, sizeof(*state));
    close(audit_fd);
    return 1;
  }
  audit_event("server.started", 0, 0, 0, LS_STATUS_OK, 0, 0);
  LS_INFO("TLS 1.3 server listening on %s:%s; shared lease table manages %d resources",
          bind_address, port, RESOURCE_COUNT);

  while (!shutting_down) {
    if (credentials_reload_requested) {
      credentials_reload_requested = 0;
      (void)reload_credentials();
    }
    reap_children(0);
    struct pollfd listener = {.fd = listener_fd, .events = POLLIN};
    int ready = poll(&listener, 1, 1000);
    if (ready == 0) continue;
    if (ready < 0) {
      if (errno == EINTR || shutting_down) continue;
      LS_WARN("poll failed: %s", strerror(errno));
      continue;
    }
    if (!(listener.revents & POLLIN)) continue;
    int client_fd = accept(listener_fd, NULL, NULL);
    if (client_fd < 0) {
      if (errno == EINTR || shutting_down || errno == EBADF) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      LS_WARN("accept failed: %s", strerror(errno));
      continue;
    }
    if (child_count >= MAX_CHILDREN) {
      close(client_fd);
      reap_children(0);
      continue;
    }
    pid_t child = fork();
    if (child == 0) {
      close(listener_fd);
      listener_fd = -1;
      if (ls_set_socket_timeouts(client_fd, REQUEST_TIMEOUT_MS) != 0) {
        LS_WARN("could not set client socket timeouts: %s", strerror(errno));
        ls_close_tcp(client_fd);
        _exit(1);
      }
      if (ls_tls_accept(client_fd, REQUEST_TIMEOUT_MS) != 0) {
        audit_event("tls.handshake_failed", 0, 0, 0,
                    LS_STATUS_UNAUTHENTICATED, 0, 0);
        ls_close_tcp(client_fd);
        _exit(1);
      }
      serve_client(client_fd);
      ls_close_tcp(client_fd);
      _exit(0);
    }
    close(client_fd);
    if (child < 0) {
      LS_WARN("fork failed: %s", strerror(errno));
      continue;
    }
    children[child_count++] = child;
  }

  LS_INFO("shutdown requested; waiting for %zu client workers", child_count);
  for (size_t i = 0; i < child_count; ++i) (void)kill(children[i], SIGTERM);
  while (child_count) reap_children(1);
  if (listener_fd >= 0) close(listener_fd);
  LS_INFO("served %llu requests",
          (unsigned long long)state->total_requests);
  audit_event("server.stopped", 0, 0, 0, LS_STATUS_OK, 0, 0);
  pthread_mutex_destroy(&state->mutex);
  munmap(state, sizeof(*state));
  close(audit_fd);
  return 0;
}
