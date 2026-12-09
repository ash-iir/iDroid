// What a daemon does to act for a user's persona and to keep keychain items:
//  - a voucher with a persona (bank attribute), adopted through libdispatch, makes that
//    the thread's current persona, and dropping it gives the process's back;
//  - a key wrapped by the keybag (AppleKeyStore) unwraps to the same key, and only as
//    the class it was wrapped for.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

kern_return_t mach_voucher_attr_command(mach_voucher_t, mach_voucher_attr_key_t, mach_voucher_attr_command_t,
                                        mach_voucher_attr_content_t, mach_voucher_attr_content_size_t,
                                        mach_voucher_attr_content_t, mach_voucher_attr_content_size_t*);
typedef struct voucher_s* voucher_t;
voucher_t voucher_copy_with_persona_mach_voucher(mach_voucher_t);
voucher_t voucher_adopt(voucher_t);
uid_t voucher_get_current_persona(void);
int sandbox_container_path_for_pid(pid_t, char* buffer, size_t size);
int sandbox_check(pid_t pid, const char* operation, int type, ...);
int sandbox_init_with_parameters(const char* profile, uint64_t flags, const char* const parameters[], char** errorbuf);

static mach_voucher_t persona_voucher(uint32_t persona) {
  struct {
    mach_voucher_attr_recipe_data_t r;
    struct { uint32_t persona_id; uint64_t unique_pid; } info;
  } recipe = {{.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = 611 /*BANK_MODIFY_PERSONA*/, .content_size = 16},
              {persona, 0}};
  mach_voucher_t kv = MACH_VOUCHER_NULL;
  kern_return_t kr = host_create_mach_voucher(mach_host_self(), (mach_voucher_attr_raw_recipe_array_t)&recipe,
                                              sizeof recipe, &kv);
  return kr ? MACH_VOUCHER_NULL : kv;
}

int main(void) {
  int bad = 0;
  uid_t mine = voucher_get_current_persona();
  enum { kOther = 1001 };
  mach_voucher_t kv = persona_voucher(kOther);
  uint32_t id = 0;
  mach_voucher_attr_content_size_t size = sizeof id;
  kern_return_t kr = kv ? mach_voucher_attr_command(kv, MACH_VOUCHER_ATTR_KEY_BANK, 3 /*BANK_PERSONA_ID*/, NULL, 0,
                                                    (mach_voucher_attr_content_t)&id, &size) : KERN_FAILURE;
  printf("persona voucher: %s, its persona %u (kr %d)\n", kv ? "made" : "null", id, kr);
  bad += !kv || kr || id != kOther;

  // As UserManagement does it: the task's own voucher first (mach_voucher_persona_self),
  // then one for the other persona made from it.
  mach_voucher_attr_recipe_data_t self_recipe[2] = {
      {.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = 610 /*BANK_CREATE*/},
      {.key = MACH_VOUCHER_ATTR_KEY_BANK, .command = MACH_VOUCHER_ATTR_SEND_PREPROCESS}};
  mach_voucher_t self_kv = MACH_VOUCHER_NULL;
  host_create_mach_voucher(mach_host_self(), (mach_voucher_attr_raw_recipe_array_t)self_recipe, sizeof self_recipe,
                           &self_kv);
  printf("the task's own voucher: %s\n", self_kv ? "made" : "null");
  bad += !self_kv;

  voucher_t v = voucher_copy_with_persona_mach_voucher(kv);
  voucher_t before = voucher_adopt(v);
  uid_t during = voucher_get_current_persona();
  voucher_adopt(before);
  uid_t after = voucher_get_current_persona();
  printf("current persona: %u, with the voucher adopted %u, afterwards %u\n", mine, during, after);
  bad += during != kOther || after != mine;

  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
  io_connect_t conn = 0;
  IOServiceOpen(svc, mach_task_self(), 0, &conn);
  uint8_t key[32], wrapped[128], back[32];
  for (int i = 0; i < 32; ++i) key[i] = (uint8_t)(i * 7 + 1);
  uint64_t in[2] = {0 /*handle*/, 7 /*class*/}, cls = 0;
  uint32_t ncls = 1;
  size_t wlen = sizeof wrapped, blen = sizeof back;
  kr = IOConnectCallMethod(conn, 10, in, 2, key, sizeof key, &cls, &ncls, wrapped, &wlen);
  kern_return_t kr2 = IOConnectCallMethod(conn, 11, in, 2, wrapped, wlen, NULL, NULL, back, &blen);
  printf("key wrap: kr %#x, %zu bytes, class %llu; unwrap: kr %#x, %zu bytes, %s\n", kr, wlen, cls, kr2, blen,
         blen == 32 && !memcmp(key, back, 32) ? "same key" : "DIFFERENT");
  bad += kr || kr2 || wlen != 40 || blen != 32 || memcmp(key, back, 32);
  in[1] = 6;  // another class
  blen = sizeof back;
  kr2 = IOConnectCallMethod(conn, 11, in, 2, wrapped, wlen, NULL, NULL, back, &blen);
  printf("unwrap as another class: %s\n", kr2 ? "refused" : "accepted");
  bad += kr2 == 0;

  // This test has no app container: the path comes back empty, not untouched.
  char path[1024];
  memset(path, 0xEE, sizeof path);
  int sr = sandbox_container_path_for_pid(getpid(), path, sizeof path);
  printf("sandbox container path: %d, '%s'\n", sr, path[0] == (char)0xEE ? "<not written>" : path);
  bad += sr != 0 || path[0] != 0;

  // sandbox_check with no operation asks whether a process is sandboxed. This program has
  // no profile and launchd has none; nothing is denied (profiles are not evaluated). Once
  // it applies a profile to itself it is sandboxed, and still nothing is denied.
  int self_boxed = sandbox_check(getpid(), NULL, 0);
  int init_boxed = sandbox_check(1, NULL, 0);
  int denied = sandbox_check(getpid(), "mach-lookup", 2 /*SANDBOX_FILTER_GLOBAL_NAME*/, "com.apple.cfprefsd.daemon");
  char* err = NULL;
  int applied = sandbox_init_with_parameters("temporary-sandbox", 2 /*SANDBOX_NAMED_BUILTIN*/, NULL, &err);
  int now_boxed = sandbox_check(getpid(), NULL, 0);
  int now_denied = sandbox_check(getpid(), "mach-lookup", 2, "com.apple.cfprefsd.daemon");
  printf("sandbox_check: sandboxed %d, launchd %d, denied %d; profile applied %d (%s): sandboxed %d, denied %d\n",
         self_boxed, init_boxed, denied, applied, err ? err : "", now_boxed, now_denied);
  bad += self_boxed != 0 || init_boxed != 0 || denied != 0 || applied != 0 || now_boxed != 1 || now_denied != 0;

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
