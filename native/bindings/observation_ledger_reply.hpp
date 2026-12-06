#pragma once
#include "native/bindings/observation_ledger.hpp"
#include "portal/backends/python.h"
namespace portal {
template <> struct py_backend::converter<pal_shell::ObservationReply> {
  static PyObject* to(context_t&, pal_shell::ObservationReply const& value) noexcept {
    auto* result =
        Py_BuildValue("(iKK)", static_cast<int>(value.code), static_cast<unsigned long long>(value.value), static_cast<unsigned long long>(value.generation));
    // The Portal receiver pins this ABI route until conversion returns. No
    // authority may be stranded if its newly issued handle cannot reach Python.
    if(!result && value.publication) {
      if(value.compensation == pal_shell::ObservationReply::Compensation::claim) (void)value.publication->release(value.value, value.generation);
      else if(value.compensation == pal_shell::ObservationReply::Compensation::capture) (void)value.publication->discard_capture(value.value);
      else if(value.compensation == pal_shell::ObservationReply::Compensation::session) (void)value.publication->session_discard(value.value);
      else if(value.compensation == pal_shell::ObservationReply::Compensation::work) (void)value.publication->work_abort(value.value);
      else if(value.compensation == pal_shell::ObservationReply::Compensation::pending) (void)value.publication->pending_discard(value.value);
      else (void)value.publication->retire(value.value);
    }
    return result;
  }
};
}
