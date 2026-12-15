#ifndef LEASE_PROTOCOL_H
#define LEASE_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_MAGIC 0x4c534531u
#define LS_VERSION 1u
#define LS_HEADER_SIZE 20u
#define LS_MAX_PAYLOAD 32768u
#define LS_CHARGER_COUNT 20u
#define LS_CORRIDOR_COUNT 15u
#define LS_CORRIDOR_CAPACITY 5u
#define LS_DEMO_ROBOT_ID 512u
#define LS_DEMO_TEST_ID_FIRST 601u
#define LS_DEMO_TEST_ID_LAST 700u
#define LS_DEMO_CHARGER_INDEX LS_CHARGER_COUNT
#define LS_DEMO_CORRIDOR_INDEX LS_CORRIDOR_COUNT
#define LS_RESOURCE_COUNT (LS_CHARGER_COUNT + LS_CORRIDOR_COUNT + 2u)

enum ls_opcode {
  LS_OP_AUTH = 1,
  LS_OP_REQUEST_LEASE = 2,
  LS_OP_RENEW_LEASE = 3,
  LS_OP_RELEASE_LEASE = 4,
  LS_OP_STATUS = 5,
  LS_OP_HEARTBEAT = 6,
  LS_OP_GET_SYSINFO = 7
};

enum ls_status {
  LS_STATUS_OK = 0,
  LS_STATUS_BUSY = 1,
  LS_STATUS_INVALID = 2,
  LS_STATUS_UNAUTHENTICATED = 3,
  LS_STATUS_NOT_OWNER = 4,
  LS_STATUS_NOT_FOUND = 5,
  LS_STATUS_INTERNAL = 6,
  LS_STATUS_FORBIDDEN = 7
};

enum ls_robot_power_state {
  LS_ROBOT_POWER_ONLINE = 0,
  LS_ROBOT_POWER_MANUAL_OFF = 1,
  LS_ROBOT_POWER_DEPLETED = 2
};

enum ls_robot_power_command {
  LS_ROBOT_COMMAND_POWER_OFF = 1,
  LS_ROBOT_COMMAND_REBOOT = 2,
  LS_ROBOT_COMMAND_RESCUE_RESET = 3
};

enum ls_robot_flags {
  LS_ROBOT_FLAG_LEASE_ACTIVE = 1u << 0,
  LS_ROBOT_FLAG_CONNECTED = 1u << 1,
  LS_ROBOT_FLAG_MANUAL_OFF = 1u << 2,
  LS_ROBOT_FLAG_DEPLETED = 1u << 3
};

typedef struct {
  uint8_t opcode;
  uint16_t flags;
  uint32_t request_id;
  uint32_t payload_len;
  uint8_t payload[LS_MAX_PAYLOAD];
} ls_packet;

uint32_t ls_crc32(const void *data, size_t length);
int ls_send_packet(int fd, uint8_t opcode, uint16_t flags,
                   uint32_t request_id, const void *payload,
                   uint32_t payload_len, int timeout_ms);
int ls_recv_packet(int fd, ls_packet *packet, int timeout_ms);
void ls_put_u16(uint8_t *out, uint16_t value);
void ls_put_u32(uint8_t *out, uint32_t value);
void ls_put_u64(uint8_t *out, uint64_t value);
uint16_t ls_get_u16(const uint8_t *in);
uint32_t ls_get_u32(const uint8_t *in);
uint64_t ls_get_u64(const uint8_t *in);
void ls_put_f32(uint8_t *out, float value);
float ls_get_f32(const uint8_t *in);

#ifdef __cplusplus
}
#endif
#endif
