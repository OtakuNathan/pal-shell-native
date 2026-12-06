#pragma once
#include "native/service/host_recovery.hpp"
#include "portal/backends/python.h"
namespace portal::pal_shell {
class HostRecovery final : public ::pal::shell::service::host_recovery::Service {
public:
  explicit HostRecovery(unsigned unit) : Service(unit) {}
};
using RecoveryReply = ::pal::shell::service::host_recovery::Reply;
}
namespace portal {
template <> struct py_backend::converter<pal_shell::RecoveryReply> {
  static PyObject* to(context_t&, pal_shell::RecoveryReply const& reply) {
    auto* result = Py_BuildValue("(iKIIi)", reply.code, static_cast<unsigned long long>(reply.ticket), static_cast<unsigned>(reply.stage), reply.attempt,
                                 static_cast<int>(reply.outcome));
    if(!result && reply.publication) (void)reply.publication->abandon(reply.ticket);
    return result;
  }
};
}
