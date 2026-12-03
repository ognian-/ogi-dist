#include <ogi/coro/deadline_stop.hpp>

#include <ogi/config.hpp>

namespace ogi {
namespace {

bool valid_time(timespec time) noexcept {
  return time.sec >= 0 && time.nsec >= 0 && time.nsec < 1'000'000'000;
}

bool fits_host_time(timespec time) noexcept {
  return timespec::from_c(time.to_c()) == time;
}

} // namespace

int sleep_for(timespec duration) noexcept {
  if (!valid_time(duration)) return EINVAL;
  if (!fits_host_time(duration)) return EOVERFLOW;
  auto remaining = duration.to_c();
  for (;;) {
    ::timespec next{};
    if (::nanosleep(&remaining, &next) == 0) return 0;
    const int error = errno;
    if (error != EINTR) return error ? error : EIO;
    remaining = next;
  }
}

void* deadline_stop::watch(void* context) noexcept {
  auto& self = *static_cast<deadline_stop*>(context);
  const auto until = self.until_.to_c();
  self.lock_.lock();
  int status{};
  while (!self.finished_ && status == 0)
    status = ::pthread_cond_timedwait(&self.cv_, self.lock_.native(), &until);
  const bool request = !self.finished_;
  self.lock_.unlock();
  // An unexpected wait failure must also stop the activity guarded by this
  // deadline. Run callbacks outside the lock so completion can be joined.
  if (request) (void)self.stop_.request_stop();
  return nullptr;
}

int deadline_stop::start(timespec absolute_monotonic, size_t stack_bytes) noexcept {
  if (started_) return EALREADY;
  if (!valid_time(absolute_monotonic)) return EINVAL;
  if (!fits_host_time(absolute_monotonic)) return EOVERFLOW;
#if OGI_PLATFORM_LINUX || OGI_PLATFORM_FREEBSD
  pthread_condattr_t condition;
  if (const int error = ::pthread_condattr_init(&condition)) return error;
  int status = ::pthread_condattr_setclock(&condition, CLOCK_MONOTONIC);
  if (status == 0) status = ::pthread_cond_init(&cv_, &condition);
  (void)::pthread_condattr_destroy(&condition);
  if (status != 0) return status;

  until_ = absolute_monotonic;
  pthread_attr_t thread;
  status = ::pthread_attr_init(&thread);
  if (status == 0) {
    if (stack_bytes) {
#if OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE
      status = ::pthread_attr_setstacksize(&thread, stack_bytes);
#else
      status = ENOTSUP;
#endif
    }
    if (status == 0) status = ::pthread_create(&watcher_, &thread, watch, this);
    (void)::pthread_attr_destroy(&thread);
  }
  if (status != 0) {
    (void)::pthread_cond_destroy(&cv_);
    return status;
  }
  started_ = true;
  return 0;
#else
  (void)stack_bytes;
  return ENOTSUP;
#endif
}

deadline_stop::~deadline_stop() {
  if (!started_) return;
  lock_.lock();
  finished_ = true;
  if (::pthread_cond_signal(&cv_) != 0) ogi::trap();
  lock_.unlock();
  if (::pthread_join(watcher_, nullptr) != 0) ogi::trap();
  (void)::pthread_cond_destroy(&cv_);
}

} // namespace ogi
