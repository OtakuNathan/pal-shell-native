#include "native/io/local_reply_writer.hpp"
#include <new>
namespace pal::shell::io {
std::optional<LocalReplyWriter::InitFailure> LocalReplyWriter::initialize_executor() noexcept {
  try { executor_.emplace(std::nothrow, &loop_, 4); }
  catch(const std::bad_alloc&) { return InitFailure{InitStage::allocation}; }
  if(const auto code = executor_->error()) return InitFailure{InitStage::executor, code};
  return std::nullopt;
}
}
