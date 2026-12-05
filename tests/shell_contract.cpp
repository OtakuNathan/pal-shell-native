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

// Every declaration is replayed into both Portal projections and a unique
// wire descriptor. These are compile-time probes, not registrations.
#define SHELL_METHOD(Name, Id, Revision, Reply, Request)                                                                                                       \
  static_assert(std::is_same_v<typename ExportRoutes<portal::export_groups::Name, Reply(Request)>::type, pal::shell::contract::wire_projection::Name>);        \
  static_assert(std::is_same_v<typename ImportRoutes<portal::import_symbols::Name, Reply(Request)>::type, pal::shell::contract::wire_projection::Name>);
#include "native/contract/shell_service.def"
#undef SHELL_METHOD
constexpr unsigned shell_method_ids[] = {
#define SHELL_METHOD(Name, Id, Revision, Reply, Request) Id,
#include "native/contract/shell_service.def"
#undef SHELL_METHOD
};
constexpr bool unique_method_ids() noexcept {
  for(unsigned i = 0; i < std::size(shell_method_ids); ++i)
    for(unsigned j = i + 1; j < std::size(shell_method_ids); ++j)
      if(shell_method_ids[i] == shell_method_ids[j]) return false;
  return true;
}
static_assert(std::size(shell_method_ids) == 15 && unique_method_ids());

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
  CHECK(foreign);
  auto binding = BindingId::parse("binding");
  auto other_binding = BindingId::parse("other");
  CHECK(binding && other_binding);
  BoundObservation owned{TargetId{0}, *binding, *a};
  BoundObservation different_epoch{TargetId{0}, *binding, *foreign};
  BoundObservation different_target{TargetId{1}, *binding, *a};
  BoundObservation different_binding{TargetId{0}, *other_binding, *a};
  CHECK(!may_replace(owned, different_epoch, true, false));
  CHECK(!may_replace(owned, different_target, true, false));
  CHECK(!may_replace(owned, different_binding, true, false));
  CHECK(!may_replace(owned, owned, true, true));
  CHECK(!may_replace(owned, owned, false, false));
  CHECK(may_replace(owned, owned, true, false));
  auto b = a->snapshot;
  b.captured.stdout_bytes = ByteCursor{2};
  CHECK(!nonregressing(a->snapshot, b));
  b = a->snapshot;
  b.sequence = EventSequence{3};
  CHECK(nonregressing(a->snapshot, b));
  OutputWire output;
  output.epoch = "epoch";
  CHECK(!decode_output(output));
  output.local.present = true;
  output.local.value = 12;
  CHECK(decode_output(output));
  output.remote.present = true;
  output.remote.value = "remote";
  CHECK(!decode_output(output));
  output.local.present = false;
  CHECK(decode_output(output));
  QueryWire pending;
  pending.identity = {"epoch", "op"};
  CHECK(valid_query(pending));
  pending.snapshot.present = true;
  CHECK(!valid_query(pending));
  pending.state = static_cast<std::uint8_t>(QueryState::complete);
  pending.snapshot.value = {{"epoch", 0}, 2, 1, static_cast<std::uint8_t>(ProcessState::exited), 3, 4, {}};
  CHECK(valid_query(pending));
  pending.snapshot.value.state = static_cast<std::uint8_t>(ProcessState::running);
  CHECK(!valid_query(pending));
  pending.snapshot.value.identity.session = 1;
  CHECK(valid_query(pending));
  pending.snapshot.value.identity.epoch = "stale";
  CHECK(!valid_query(pending));
  pending.snapshot.present = false;
  pending.control.present = true;
  pending.control.value.kind = static_cast<std::uint8_t>(ControlReceiptKind::input_accepted);
  CHECK(valid_query(pending));
  pending.control.value.kind = 255;
  CHECK(!valid_query(pending));
  SessionControlWire control{{"epoch", "operation"}, {"epoch", 1}};
  CHECK(valid_control_identity(control));
  CHECK(!valid_watch_shape({control, 0, 1}));
  CHECK(valid_watch_shape({control, 300000, 1}));
  CHECK(!valid_extend_shape({control, 0}));
  CHECK(valid_resize_shape({control, 24, 80}));
  control.session.epoch = "other";
  CHECK(!valid_control_identity(control));
  SubmitWire fixture;
  fixture.identity = {"epoch", "fixture"};
  fixture.command = "fixture-only";
  CHECK(valid_submission_shape(fixture));
  fixture.tty = true;
  fixture.stdin_text.present = true;
  CHECK(!valid_submission_shape(fixture));
  fixture.tty = false;
  CHECK(valid_submission_shape(fixture));
  w::bytes encoded_fixture;
  CHECK(w::encode_into<w::record<SubmitWire>>(fixture, encoded_fixture) == w::errc::ok);
  auto decoded_fixture = w::decode<w::record<SubmitWire>>(w::view(encoded_fixture));
  CHECK(decoded_fixture && valid_submission_shape(decoded_fixture.value));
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
