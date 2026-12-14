#include "lease/protocol.h"
#include "lease/tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int transfer_exact(int fd, void *buffer, size_t length, int sending,
                          int timeout_ms) {
  if (fd < 0 || !buffer || timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  const int tls_result =
      ls_tls_transfer_exact(fd, buffer, length, sending, timeout_ms);
  if (tls_result != LS_TLS_IO_PLAIN) return tls_result;
  struct timespec deadline;
  if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) return -1;
  deadline.tv_sec += timeout_ms / 1000;
  deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    ++deadline.tv_sec;
    deadline.tv_nsec -= 1000000000L;
  }

  uint8_t *cursor = buffer;
  size_t offset = 0;
  while (offset < length) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
    const int64_t remaining_ns =
        (int64_t)(deadline.tv_sec - now.tv_sec) * 1000000000LL +
        deadline.tv_nsec - now.tv_nsec;
    if (remaining_ns <= 0) {
      errno = ETIMEDOUT;
      return -1;
    }
    int remaining_ms = (int)((remaining_ns + 999999LL) / 1000000LL);
    struct pollfd descriptor = {.fd = fd, .events = sending ? POLLOUT : POLLIN};
    int ready = poll(&descriptor, 1, remaining_ms);
    if (ready < 0 && errno == EINTR) continue;
    if (ready == 0) {
      errno = ETIMEDOUT;
      return -1;
    }
    if (ready < 0 || (descriptor.revents & (POLLERR | POLLNVAL))) {
      return -1;
    }
    if (!(descriptor.revents & (sending ? POLLOUT : POLLIN))) {
      if (descriptor.revents & POLLHUP) {
        errno = ECONNRESET;
        return -1;
      }
      continue;
    }
    ssize_t count = sending
        ? send(fd, cursor + offset, length - offset, MSG_NOSIGNAL)
        : recv(fd, cursor + offset, length - offset, 0);
    if (count <= 0) {
      if (count == 0) errno = ECONNRESET;
      return -1;
    }
    offset += (size_t)count;
  }
  return 0;
}

uint32_t ls_crc32(const void *data, size_t length) {
  const uint8_t *bytes = data;
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < length; ++i) {
    crc ^= bytes[i];
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
  }
  return ~crc;
}

void ls_put_u16(uint8_t *out, uint16_t value) {
  out[0] = (uint8_t)(value >> 8);
  out[1] = (uint8_t)value;
}

void ls_put_u32(uint8_t *out, uint32_t value) {
  out[0] = (uint8_t)(value >> 24);
  out[1] = (uint8_t)(value >> 16);
  out[2] = (uint8_t)(value >> 8);
  out[3] = (uint8_t)value;
}

void ls_put_u64(uint8_t *out, uint64_t value) {
  for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(value >> (56u - i * 8u));
}

uint16_t ls_get_u16(const uint8_t *in) {
  return (uint16_t)(((uint16_t)in[0] << 8) | in[1]);
}

uint32_t ls_get_u32(const uint8_t *in) {
  return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) |
         ((uint32_t)in[2] << 8) | in[3];
}

uint64_t ls_get_u64(const uint8_t *in) {
  uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i) value = (value << 8) | in[i];
  return value;
}

void ls_put_f32(uint8_t *out, float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  ls_put_u32(out, bits);
}

float ls_get_f32(const uint8_t *in) {
  uint32_t bits = ls_get_u32(in);
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static void encode_header(uint8_t header[LS_HEADER_SIZE], uint8_t opcode,
                          uint16_t flags, uint32_t request_id,
                          uint32_t payload_len, uint32_t checksum) {
  ls_put_u32(header, LS_MAGIC);
  header[4] = LS_VERSION;
  header[5] = opcode;
  ls_put_u16(header + 6, flags);
  ls_put_u32(header + 8, request_id);
  ls_put_u32(header + 12, payload_len);
  ls_put_u32(header + 16, checksum);
}

int ls_send_packet(int fd, uint8_t opcode, uint16_t flags,
                   uint32_t request_id, const void *payload,
                   uint32_t payload_len, int timeout_ms) {
  if (payload_len > LS_MAX_PAYLOAD || (payload_len && payload == NULL)) return -1;
  uint8_t header[LS_HEADER_SIZE];
  uint8_t crc_input[LS_HEADER_SIZE - 4 + LS_MAX_PAYLOAD];
  encode_header(header, opcode, flags, request_id, payload_len, 0);
  memcpy(crc_input, header, LS_HEADER_SIZE - 4);
  if (payload_len) memcpy(crc_input + LS_HEADER_SIZE - 4, payload, payload_len);
  uint32_t crc = ls_crc32(crc_input, LS_HEADER_SIZE - 4 + payload_len);
  ls_put_u32(header + 16, crc);
  if (transfer_exact(fd, header, sizeof(header), 1, timeout_ms) != 0) return -1;
  if (payload_len &&
      transfer_exact(fd, (void *)payload, payload_len, 1, timeout_ms) != 0) return -1;
  return 0;
}

int ls_recv_packet(int fd, ls_packet *packet, int timeout_ms) {
  if (!packet) return -1;
  uint8_t header[LS_HEADER_SIZE];
  if (transfer_exact(fd, header, sizeof(header), 0, timeout_ms) != 0) return -1;
  uint32_t magic = ls_get_u32(header);
  uint32_t payload_len = ls_get_u32(header + 12);
  if (magic != LS_MAGIC || header[4] != LS_VERSION || payload_len > LS_MAX_PAYLOAD) {
    return -1;
  }
  if (payload_len &&
      transfer_exact(fd, packet->payload, payload_len, 0, timeout_ms) != 0) return -1;
  uint8_t crc_input[LS_HEADER_SIZE - 4 + LS_MAX_PAYLOAD];
  memcpy(crc_input, header, LS_HEADER_SIZE - 4);
  if (payload_len) memcpy(crc_input + LS_HEADER_SIZE - 4, packet->payload, payload_len);
  if (ls_crc32(crc_input, LS_HEADER_SIZE - 4 + payload_len) != ls_get_u32(header + 16)) {
    return -1;
  }
  packet->opcode = header[5];
  packet->flags = ls_get_u16(header + 6);
  packet->request_id = ls_get_u32(header + 8);
  packet->payload_len = payload_len;
  return 0;
}
