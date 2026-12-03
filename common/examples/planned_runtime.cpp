#include <ogi/coro/runtime.hpp>

#ifdef OGI_RUNTIME_TEST_HOOKS
#include <ogi/mman.hpp>
#endif

#include <stdio.h>

namespace {

struct records_key {};
struct frames_key {};
struct scratch_key {};

using records_component = ogi::runtime_resource_component<records_key>;
using frames_component = ogi::runtime_frame_domain_component<frames_key>;
using scratch_component = ogi::runtime_resource_component<
    scratch_key, ogi::runtime_dependencies<records_key, frames_key>>;
using application_plan = ogi::runtime_plan<records_component, frames_component,
                                           scratch_component>;

inline constexpr ogi::size_t application_storage_alignment = 65536;
inline constexpr ogi::size_t application_storage_capacity =
    ogi::size_t{1} << 20;
alignas(application_storage_alignment)
    ogi::byte application_storage[application_storage_capacity]{};

int report(const char* operation, const ogi::runtime_error& error) noexcept {
  ::fprintf(stderr, "%s failed: stage=%u resource=%u component=%zu\n",
            operation, static_cast<unsigned>(error.stage),
            static_cast<unsigned>(error.resource), error.component_index);
  return 1;
}

}  // namespace

int main() {
  static constexpr ogi::frame_class_options frame_classes[]{
      {.usable_bytes = 512, .block_count = 8, .alignment = 64},
  };
  application_plan plan{
      records_component{{
          .backing_bytes = 4096,
          .committed_bytes = 3840,
          .metadata_bytes = 256,
          .object_count = 64,
          .slot_count = 64,
          .alignment = 4096,
      }},
      frames_component{{
          .classes = frame_classes,
          .class_count = 1,
          .oversize_policy = ogi::frame_oversize_policy::reject,
          .page_class_index = ogi::no_frame_class,
          .reservation_capacity = 2,
      }},
      scratch_component{{
          .backing_bytes = 16384,
          .committed_bytes = 16384,
          .object_count = 1,
          .slot_count = 4,
          .alignment = 4096,
      }},
  };

  auto required = plan.requirements();
  if (!required || required->backing_bytes > application_storage_capacity ||
      required->alignment > application_storage_alignment)
    return 2;

  int status = 0;
  {
    auto root = ogi::borrowed_region<application_plan::storage_tag>::try_make(
        application_storage, required->backing_bytes, required->alignment,
        {0x2402});
    if (!root) {
      status = 4;
    } else {
      auto prepared = application_plan::runtime_type::try_prepare(
          *root, plan, ogi::runtime_resource_budget::exact(*required));
      if (!prepared) {
        status = report("prepare", prepared.error());
      } else {
        auto started = prepared->start();
        if (!started) {
          status = report("start", started.error());
          // A successfully prepared owner must become joined on every branch.
          if (auto joined = prepared->join(); !joined)
            status = report("join after failed start", joined.error());
        } else {
          auto sealed = prepared->seal();
          if (!sealed) {
            status = report("seal", sealed.error());
            (void)prepared->stop();
            if (auto joined = prepared->join(); !joined)
              status = report("join after failed seal", joined.error());
          } else {
#ifdef OGI_RUNTIME_TEST_HOOKS
            ogi::detail::runtime_backing_test_hooks backing_hooks{};
            ogi::atomic_store(&backing_hooks.deny, ogi::uint8_t{1},
                              ogi::memory_order::release);
            ogi::atomic_store(
                &ogi::detail::runtime_backing_active_test_hooks,
                &backing_hooks, ogi::memory_order::release);
#endif
            auto& records = prepared->template get<records_key>();
            auto& frames = prepared->template get<frames_key>();
            auto& scratch = prepared->template get<scratch_key>();
            // Application code may now use records.data()/scratch.data()
            // within the capacities committed above. No owner is hidden here.
            if (records.size() != 4096 || scratch.size() != 16384) status = 5;

            // This is a real planned runtime service: one frame is reserved
            // from a finite caller-backed class and returned before shutdown.
            {
              auto reservation = frames.try_reserve(1, 512);
              if (!reservation) {
                status = 6;
              } else {
                auto observed = prepared->observability_snapshot();
                if (!observed.validation.within_plan() ||
                    observed.static_reservations.capacity != 68 ||
                    observed.frame_domains.current != 1 ||
                    observed.frame_domains.capacity != 8)
                  status = 6;
              }
            }

            if (auto stopped = prepared->stop(); !stopped)
              status = report("stop", stopped.error());
            if (auto joined = prepared->join(); !joined)
              status = report("join", joined.error());
#ifdef OGI_RUNTIME_TEST_HOOKS
            ogi::atomic_store(
                &ogi::detail::runtime_backing_active_test_hooks,
                static_cast<ogi::detail::runtime_backing_test_hooks*>(nullptr),
                ogi::memory_order::release);
            if (backing_hooks.map_calls != 0 ||
                backing_hooks.unmap_calls != 0 ||
                backing_hooks.advise_calls != 0 ||
                backing_hooks.residency_calls != 0 ||
                backing_hooks.lock_calls != 0 ||
                backing_hooks.unlock_calls != 0)
              status = 8;
#endif
            if (prepared->observability_snapshot().epoch !=
                ogi::runtime_observation_epoch::
                    final_before_component_destroy)
              status = 7;
          }
        }
      }
    }
  }  // The wrapper is joined before destruction.

  // application_storage remains caller-owned throughout; an application can
  // instead bind an arena or a separately planned mapping with the same
  // size/alignment/provenance facts.
  return status;
}
