// SPDX-License-Identifier: GPL-3.0-or-later

// mach_vm_read_overwrite: a read that cannot fault. Readable memory is copied into the
// caller's buffer with its size returned; an unmapped address answers
// KERN_INVALID_ADDRESS and leaves the process alive.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  int bad = 0;
  static char src[3 * 4096];
  for (unsigned i = 0; i < sizeof src; ++i) src[i] = (char)(i * 7);
  static char dst[sizeof src];
  mach_vm_size_t out = 0;
  kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)src, sizeof src,
                                            (mach_vm_address_t)dst, &out);
  printf("readable: kr %d, %llu bytes, %s\n", kr, (unsigned long long)out,
         memcmp(src, dst, sizeof src) ? "differ" : "same");
  bad += kr != KERN_SUCCESS || out != sizeof src || memcmp(src, dst, sizeof src);

  mach_vm_address_t hole = 0;
  mach_vm_allocate(mach_task_self(), &hole, 4096, VM_FLAGS_ANYWHERE);
  mach_vm_deallocate(mach_task_self(), hole, 4096);
  out = 0;
  kr = mach_vm_read_overwrite(mach_task_self(), hole, 64, (mach_vm_address_t)dst, &out);
  printf("unmapped: kr %d (KERN_INVALID_ADDRESS expected)\n", kr);
  bad += kr != KERN_INVALID_ADDRESS;

  if (bad) {
    printf("%d failed\n", bad);
    return 1;
  }
  printf("done\n");
  return 0;
}
