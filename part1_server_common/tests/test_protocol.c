#include "lease/protocol.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

int main(void) {
  const char check[] = "123456789";
  assert(ls_crc32(check, strlen(check)) == 0xcbf43926u);

  uint8_t bytes[8];
  ls_put_u16(bytes, 0x1234u);
  assert(ls_get_u16(bytes) == 0x1234u);
  ls_put_u32(bytes, 0x89abcdefu);
  assert(ls_get_u32(bytes) == 0x89abcdefu);
  ls_put_u64(bytes, 0x0123456789abcdefull);
  assert(ls_get_u64(bytes) == 0x0123456789abcdefull);
  ls_put_f32(bytes, -12.5f);
  assert(ls_get_f32(bytes) == -12.5f);
  return 0;
}
