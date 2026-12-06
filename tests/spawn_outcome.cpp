#include "process_posix.h"
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static bool deny_descriptor_allocation = false;
extern "C" void* __real_realloc(void*, size_t);
extern "C" void* __wrap_realloc(void* address, size_t size) {
  if(deny_descriptor_allocation) { deny_descriptor_allocation = false; errno = ENOMEM; return nullptr; }
  return __real_realloc(address, size);
}
static int descriptors() {
  DIR* dir = opendir("/dev/fd");
  CHECK(dir);
  int count = 0;
  while(readdir(dir)) ++count;
  closedir(dir);
  return count;
}
int main() {
  int sink = open("/dev/null", O_WRONLY | O_CLOEXEC);
  CHECK(sink >= 0);
  const int before = descriptors();
  deny_descriptor_allocation = true;
  auto no_memory = spawn_child_outcome("/bin/sh", "true", "", false, sink, sink, true);
  auto failed_allocation = std::get_if<SpawnFailure>(&no_memory);
  CHECK(failed_allocation && failed_allocation->error == ENOMEM && !failed_allocation->handshake);
  CHECK(!deny_descriptor_allocation && descriptors() == before);
  for(int i = 0; i < 20; ++i) {
    auto result = spawn_child_outcome("/no-such-shell-fixture", "true", "", false, sink, sink, true);
    auto failure = std::get_if<SpawnFailure>(&result);
    CHECK(failure && failure->error == ENOENT && failure->handshake);
    CHECK(descriptors() == before);
    int status = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
  }
  auto invalid_cwd = spawn_child_outcome("/bin/sh", "true", "/no-such-cwd-fixture", false, sink, sink);
  CHECK(std::get<SpawnFailure>(invalid_cwd).error == ENOENT);
  auto success = spawn_child_outcome("/bin/sh", "exit 7", "", false, sink, sink);
  auto child = std::get_if<Child>(&success);
  CHECK(child && child->pid > 0);
  CHECK(observe_exit(child->pid) == 0);
  const int status = reap_child(child->pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
  CHECK(descriptors() == before);
  close(sink);
}
