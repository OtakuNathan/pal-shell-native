#include "native/domain/engine_owned_output_release.hpp"
#include <cstdlib>
int main() {
  portal::pal_shell::EngineOwnedOutputRelease gate;
  if(gate.started() || gate.confirm(true) || !gate.attempt() || !gate.started() || gate.confirm(false) || !gate.attempt() || !gate.confirm(true) ||
     gate.attempt() || gate.confirm(true))
    std::abort();
}
