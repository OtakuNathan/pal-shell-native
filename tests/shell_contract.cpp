#include "native/contract/service_wire.hpp"
#define PORTAL_IMPORT_DEF "native/contract/shell_portal.def"
#define PORTAL_EXPORT_DEF "native/contract/shell_portal.def"
#include <portal/portal.h>
#undef PORTAL_IMPORT_DEF
#undef PORTAL_EXPORT_DEF
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <string_view>
using namespace pal::shell::contract;
using namespace pal::shell::contract::wire_projection;
#define CHECK(...)                                                                                                                                             \
  do {                                                                                                                                                         \
    if(!(__VA_ARGS__)) {                                                                                                                                       \
      std::fprintf(stderr, "contract line %d: %s\n", __LINE__, #__VA_ARGS__);                                                                                  \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
static_assert(!std::is_same_v<OperationId, WorkerEpoch>);
static_assert(!std::is_convertible_v<LocalOutputId, OutputToken>);
static_assert(!std::is_convertible_v<SessionId, PublicSessionId>);
static_assert(std::is_same_v<Observe::signature_t, ObservationWire(SessionWire)>);
template <class Symbol, class Signature> struct ExportRoutes;
template <class Symbol, class Signature> struct ImportRoutes;
#define SHELL_METHOD(Name, Id, Revision, Reply, Request)                                                                                                       \
  template <> struct ExportRoutes<portal::export_groups::Name, Reply(Request)> {                                                                               \
    using type = pal::shell::contract::wire_projection::Name;                                                                                                  \
  };                                                                                                                                                           \
  template <> struct ImportRoutes<portal::import_symbols::Name, Reply(Request)> {                                                                              \
    using type = pal::shell::contract::wire_projection::Name;                                                                                                  \
  };
#include "native/contract/shell_service.def"
#undef SHELL_METHOD

int main(int argc, char** argv) {
  if(argc == 2 && std::string_view(argv[1]) == "facts") {
    for(unsigned o = 0; o < 2; ++o)
      for(unsigned c = 0; c < 2; ++c)
        for(unsigned e = 0; e < 2; ++e) std::printf("ADOPT %u %u %u %u\n", o, c, e, unsigned(may_adopt({bool(o), bool(c), bool(e)})));
    for(unsigned w = 0; w < 2; ++w)
      for(unsigned s = 0; s < 2; ++s)
        for(unsigned t = 0; t < 2; ++t)
          for(unsigned b = 0; b < 2; ++b) std::printf("STALE %u %u %u %u %u\n", w, s, t, b, unsigned(is_regression({bool(w), bool(s), bool(t), bool(b)})));
    return 0;
  }
  CHECK(!WorkerEpoch::parse(""));
  CHECK(!WorkerEpoch::parse(std::string(65, 'x')));
  CHECK(!OperationId::parse(std::string("x\0y", 3)));
  CHECK(OperationId::parse("opaque-test"));
  CHECK(!decode_identity({"epoch", 0}));
  auto a = decode_snapshot({{"epoch", 1}, 2, 1, 0, 3, 4, {}});
  CHECK(a);
  auto foreign = decode_snapshot({{"other", 1}, 3, 1, 0, 3, 4, {}});
  CHECK(foreign && !may_replace(*a, *foreign, true, false));
  CHECK(!may_replace(*a, *a, true, true));
  CHECK(!may_replace(*a, *a, false, false));
  CHECK(may_replace(*a, *a, true, false));
  auto b = a->snapshot;
  b.captured.stdout_bytes = ByteCursor{2};
  CHECK(!nonregressing(a->snapshot, b));
  b = a->snapshot;
  b.sequence = EventSequence{3};
  CHECK(nonregressing(a->snapshot, b));
  ObservationWire observation;
  CHECK(!valid_observation(observation));
  observation.snapshot.present = true;
  observation.snapshot.value = {{"epoch", 1}, 2, 1, 0, 3, 4, {}};
  CHECK(valid_observation(observation));
  observation.failure.present = true;
  CHECK(!valid_observation(observation));
  observation.failure.present = false;
  rpc::router server;
  CHECK(rpc::define_export<portal::export_groups::Observe, ObservationWire(SessionWire), ExportRoutes>(server, [](SessionWire request) noexcept {
          ObservationWire response;
          response.snapshot.present = true;
          response.snapshot.value = {request, 2, 1, 0, 3, 4, {}};
          return response;
        }) == w::errc::ok);
  w::bytes req, reply;
  CHECK(rpc::encode_request<Observe>(req, {}, SessionWire{"epoch", 1}) == w::errc::ok);
  CHECK(server.dispatch_into(req, reply) == w::errc::ok);
  auto decoded = rpc::decode_response<Observe>(w::view(reply));
  CHECK(decoded && valid_observation(decoded.value));
  req.pop_back();
  CHECK(server.dispatch_into(req, reply) != w::errc::ok || !rpc::decode_response<Observe>(w::view(reply)));
}
