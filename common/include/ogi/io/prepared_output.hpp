#pragma once

#include <ogi/io/owned_buffered_fd_sink.hpp>
#include <ogi/io/owned_temporary_file.hpp>

namespace ogi::io {

enum class prepared_output_operation {
  none,state,open,create,inspect,protect,bind,
  read,write,mode,input_close,close,publish
};

// Allocation-free composition of the existing descriptor/buffer/path owners.
// Paths and scratch are BORROWED; paths outlive this owner, scratch outlives
// finish/cancel. No format, inspection, process, cancellation-token, durability
// or replace policy is supplied. After successful finish, scratch may retire
// while the temporary stays available for consumer verification/publication.
class prepared_output {
  enum class phase {fresh,acquired,bound,finished,cancelled,failed};
  owned_temporary_file temporary_{};
  owned_buffered_fd_sink sink_{};
  buffered_fd_metrics copied_{};
  int descriptor_{-1},failure_{};
  prepared_output_operation failure_operation_{prepared_output_operation::none};
  prepared_output_operation operation_{prepared_output_operation::none};
  phase phase_{phase::fresh};
  bool attempted_{},temporary_mode_{},copy_mode_{};

  int observe(prepared_output_operation,int) noexcept;
  int reject(prepared_output_operation,int) noexcept;
  int stored_failure() noexcept;
  int data_ready() noexcept;
  int begin() noexcept;
  int acquire_temporary(const char*,char*) noexcept;
  void dispose_incoming(int input,int output=-1) noexcept;
  int copy_preflight(int input,int output,span<uint8_t>,bool adopted) noexcept;
  int copy_and_finish(owned_buffered_fd_sink&,int,uint64_t,span<uint8_t>,unsigned) noexcept;

 public:
  prepared_output() noexcept = default;
  ~prepared_output();
  prepared_output(const prepared_output&) = delete;
  prepared_output& operator=(const prepared_output&) = delete;
  prepared_output(prepared_output&&) = delete;
  prepared_output& operator=(prepared_output&&) = delete;

  [[nodiscard]] int open_exclusive(const char*,unsigned mode=0666) noexcept;
  // Distinct incoming FDs are consumed even on rejection. Rejecting an integer
  // equal to the currently owned FD preserves that existing owner.
  [[nodiscard]] int adopt(int descriptor) noexcept;
  [[nodiscard]] int create_temporary(const char* destination,char* temporary_template) noexcept;
  [[nodiscard]] int bind_buffer(span<uint8_t>) noexcept;
  [[nodiscard]] int byte(uint8_t) noexcept;
  [[nodiscard]] int raw(span<const uint8_t>) noexcept;
  [[nodiscard]] int flush() noexcept;

  // Flush then close. A failure retires the remaining FD without another flush
  // and safely cleans a temporary. Successful temporary finish does not publish.
  [[nodiscard]] int finish() noexcept;
  // Never flush. Close once, then existing identity-safe cleanup. Zero does NOT
  // promise cleanup: inspect temporary_cleaned(). Repeat may retry path cleanup.
  [[nodiscard]] int cancel() noexcept;
  // Failed publication remains retryable; link success cannot be withdrawn by
  // subsequent temporary-cleanup failure. Wrong-phase calls do not poison data.
  [[nodiscard]] int publish_no_replace() noexcept;

  // Consume owned inputs, copy exactly expected_bytes plus an EOF probe, apply
  // optional mode only after successful copying, then close input before output.
  // Error priority: copy,mode,input-close,output-close. A fresh adopted identical
  // pair is EINVAL/nonconsuming; other valid incoming FDs retire on rejection.
  // Both return with descriptors retired; a successful temporary stays sealed.
  [[nodiscard]] int copy_temporary(const char*,char*,int input,uint64_t expected_bytes,
      span<uint8_t> scratch,unsigned final_mode=0) noexcept;
  // Same exact-copy contract as copy_temporary, with a borrowed source path.
  // Opens and verifies a regular input before acquiring a temporary output.
  [[nodiscard]] int copy_temporary_from_path(const char*,char*,const char* input,
      uint64_t expected_bytes,span<uint8_t> scratch,unsigned final_mode=0) noexcept;
  [[nodiscard]] int copy_adopted(int output,int input,uint64_t expected_bytes,
      span<uint8_t> scratch,unsigned final_mode=0) noexcept;

  [[nodiscard]] bool owns_descriptor() const noexcept {return sink_.owns_descriptor();}
  [[nodiscard]] prepared_output_operation error_operation() const noexcept {return operation_;}
  [[nodiscard]] const buffered_fd_metrics& metrics() const noexcept {return copy_mode_?copied_:sink_.metrics();}
  [[nodiscard]] const char* temporary_path() const noexcept {return temporary_.path();}
  [[nodiscard]] bool temporary_created() const noexcept {return temporary_.temporary_created();}
  [[nodiscard]] bool published() const noexcept {return temporary_.published();}
  [[nodiscard]] bool temporary_cleaned() const noexcept {return temporary_.temporary_cleaned();}
};

} // namespace ogi::io
