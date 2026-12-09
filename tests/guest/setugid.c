// pthread_setugid_np, as MobileInstallationHelperService and installd use it: a root thread
// acts as _installd (33) for a while and goes back with KAUTH_UID_NONE / KAUTH_GID_NONE,
// (~0 - 100). libc aborts the process when the way back fails ("pthread_setugid_np failed
// to restore root privs from 33/33"). The way back works the same with 0xffffffff for both,
// other threads keep the process's identity, and nesting is refused as on XNU.
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define UID_NONE ((uid_t)~0u - 100)
#define GID_NONE ((gid_t)~0u - 100)

static void* other_thread(void* arg) {
  *(uid_t*)arg = geteuid();
  return NULL;
}

int main(void) {
  int bad = 0;
  if (geteuid() != 0) {
    printf("not root (euid %u): nothing to check\n", geteuid());
    return 1;
  }
  int r = pthread_setugid_np(33, 33);
  printf("assume 33/33: %d, euid %u egid %u\n", r, geteuid(), getegid());
  bad += r != 0 || geteuid() != 33 || getegid() != 33;

  uid_t seen = 12345;
  pthread_t t;
  pthread_create(&t, NULL, other_thread, &seen);
  pthread_join(t, NULL);
  printf("another thread meanwhile: euid %u\n", seen);
  bad += seen != 0;

  r = pthread_setugid_np(44, 44);
  printf("assume again while assuming: %d (EPERM expected)\n", r);
  bad += r == 0;

  r = pthread_setugid_np(UID_NONE, GID_NONE);
  printf("back with KAUTH_UID_NONE: %d, euid %u egid %u\n", r, geteuid(), getegid());
  bad += r != 0 || geteuid() != 0 || getegid() != 0;

  r = pthread_setugid_np(33, 33);
  int back = pthread_setugid_np((uid_t)~0u, (gid_t)~0u);
  printf("assume and back with 0xffffffff: %d %d, euid %u\n", r, back, geteuid());
  bad += r != 0 || back != 0 || geteuid() != 0;

  r = pthread_setugid_np(UID_NONE, GID_NONE);
  printf("back with nothing assumed: %d, euid %u\n", r, geteuid());
  bad += r != 0 || geteuid() != 0;

  if (bad) {
    printf("%d failed\n", bad);
    return 1;
  }
  printf("done\n");
  return 0;
}
