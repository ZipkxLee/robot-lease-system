#define _POSIX_C_SOURCE 200809L
#include "lease/auth.h"

#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void test_hmac_vector(void) {
  const uint8_t key[20] = {
      0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
      0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b};
  const uint8_t message[] = "Hi There";
  const uint8_t expected[LS_AUTH_PROOF_SIZE] = {
      0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53,
      0x5c, 0xa8, 0xaf, 0xce, 0xaf, 0x0b, 0xf1, 0x2b,
      0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7,
      0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7};
  uint8_t actual[LS_AUTH_PROOF_SIZE];
  assert(ls_hmac_sha256(key, sizeof(key), message, sizeof(message) - 1,
                        actual) == 0);
  assert(memcmp(actual, expected, sizeof(expected)) == 0);
}

static void test_credential_rotation_selection(void) {
  char path[] = "/tmp/lease-credentials-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  assert(fchmod(fd, S_IRUSR | S_IWUSR) == 0);
  FILE *file = fdopen(fd, "w");
  assert(file);
  const uint64_t grace_until = (uint64_t)time(NULL) + 60;
  assert(fprintf(file,
                 "101 4 1 %llu %064d\n"
                 "101 5 1 0 %064d\n"
                 "4294967294 1 2 0 %064d\n",
                 (unsigned long long)grace_until, 1, 2, 3) > 0);
  assert(fclose(file) == 0);

  ls_credential *entries = NULL;
  size_t entry_count = 0;
  assert(ls_load_credentials_file(path, &entries, &entry_count) == 0);
  ls_credential selected = {0};
  assert(ls_select_credential(entries, entry_count, 101,
                              LS_PERMISSION_ROBOT_OPS, &selected) == 0);
  assert(selected.key_id == 5);
  assert(ls_select_credential(entries, entry_count, 4294967294u,
                              LS_PERMISSION_SYSINFO, &selected) == 0);
  assert(ls_select_credential(entries, entry_count, 101,
                              LS_PERMISSION_SYSINFO, &selected) != 0);
  ls_clear_credential(&selected);
  ls_free_credentials(entries, entry_count);
  assert(unlink(path) == 0);
}

int main(void) {
  test_hmac_vector();
  test_credential_rotation_selection();
  puts("auth tests passed");
  return 0;
}
