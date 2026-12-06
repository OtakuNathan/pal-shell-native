#include "native/service/file_transfers.hpp"
#include <cstdlib>
using Transfers = pal::shell::service::FileTransfers;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using R = Transfers::Result;
  Transfers owner(8);
  CHECK(owner.begin("a", 4, "digest") == R::ok && owner.reserved() == 4);
  CHECK(owner.begin("a", 0, "") == R::conflict);
  CHECK(owner.begin("b", 5, "") == R::capacity && owner.reserved() == 4);
  CHECK(owner.append("a", 1, "x") == R::bounds);
  CHECK(owner.append("a", 0, "ab") == R::ok);
  CHECK(owner.append("a", 0, "ab") == R::ok && owner.received("a") == 2);
  CHECK(owner.append("a", 1, "bc") == R::conflict);
  CHECK(owner.append("a", 2, "cd") == R::ok && owner.ready("a"));
  CHECK(!owner.read("a", false) && !owner.chunk("a", 0));
  CHECK(owner.finish("a", "wrong") == R::digest && owner.ready("a"));
  CHECK(owner.finish("a", "digest") == R::ok && !owner.ready("a"));
  CHECK(*owner.read("a", false) == "abcd");
  CHECK(owner.append("a", 0, "ab") == R::absent);
  CHECK(owner.store("b", "1234") == R::ok && owner.reserved() == 8);
  CHECK(owner.replace("a", "c", "12345") == R::capacity);
  CHECK(*owner.read("a", false) == "abcd" && !owner.read("c", false));
  CHECK(owner.replace("a", "c", "z") == R::ok && owner.reserved() == 5);
  CHECK(!owner.read("a", false) && *owner.chunk("c", 1) == "");
  CHECK(!owner.chunk("c", 2));
  owner.release("c"); owner.release("c");
  CHECK(owner.reserved() == 4);
  owner.set_limit(1);
  CHECK(owner.store("d", "") == R::capacity);
  owner.release("b");
  CHECK(owner.begin("empty", 0, "empty-digest") == R::ok);
  CHECK(owner.ready("empty") && owner.finish("empty", "empty-digest") == R::ok);
  CHECK(owner.read("empty", false)->empty());
  Transfers isolated(8);
  CHECK(!isolated.read("empty", false));
}
