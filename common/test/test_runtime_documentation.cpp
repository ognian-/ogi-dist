#include <ogi/coro/runtime.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

struct records_key {};
struct scratch_key {};

using records_component = ogi::runtime_resource_component<records_key>;
using scratch_component = ogi::runtime_resource_component<
    scratch_key, ogi::runtime_dependencies<records_key>>;
using example_plan = ogi::runtime_plan<records_component, scratch_component>;
using example_runtime = typename example_plan::runtime_type;

bool check(bool condition) noexcept { return condition; }

}  // namespace

int main(int argc, char** argv) {
  bool const emit_tsv = argc == 2 && ::strcmp(argv[1], "--emit-tsv") == 0;
  if (argc != 1 && !emit_tsv) return 64;

  records_component records{{
      .backing_bytes = 192,
      .committed_bytes = 96,
      .metadata_bytes = 64,
      .stack_bytes = 32,
      .object_count = 2,
      .slot_count = 3,
      .internal_kernel_handles = 1,
      .alignment = 64,
  }};
  scratch_component scratch{{
      .backing_bytes = 257,
      .virtual_bytes = 128,
      .metadata_bytes = 65,
      .stack_bytes = 64,
      .object_count = 1,
      .slot_count = 5,
      .internal_kernel_handles = 2,
      .external_kernel_admissions = 3,
      .alignment = 256,
  }};
  example_plan plan{records, scratch};

  auto layout = plan.try_layout();
  auto required = plan.requirements();
  if (!layout || !required || !plan.validate()) return 1;

  // runtime_plan lays out each complete child in declaration order, aligning
  // the next child and then the final aggregate control block.
  ogi::size_t scratch_offset{};
  ogi::size_t control_offset{};
  if (!ogi::resource_detail::checked_align_up(
          records.required.backing_bytes, scratch.required.alignment,
          scratch_offset) ||
      !ogi::resource_detail::checked_align_up(
          scratch_offset + scratch.required.backing_bytes,
          alignof(example_runtime::core_type), control_offset))
    return 2;

  if (!check(layout->size() == example_plan::component_count + 1) ||
      !check((*layout)[0].offset == 0) ||
      !check((*layout)[1].offset == scratch_offset) ||
      !check((*layout)[2].offset == control_offset) ||
      !check(required->backing_bytes ==
             control_offset + sizeof(example_runtime::core_type)) ||
      !check(required->metadata_bytes ==
             records.required.metadata_bytes + scratch.required.metadata_bytes +
                 sizeof(example_runtime::core_type)) ||
      !check(required->virtual_bytes == 128) ||
      !check(required->committed_bytes == 96) ||
      !check(required->stack_bytes == 96) ||
      !check(required->object_count ==
             records.required.object_count + scratch.required.object_count +
                 example_plan::component_count + 1) ||
      !check(required->slot_count == 8) ||
      !check(required->internal_kernel_handles == 3) ||
      !check(required->external_kernel_admissions == 3) ||
      !check(required->alignment == 256) ||
      !check(required->bound == ogi::resource_bound::exact))
    return 3;

  void* memory{};
  auto allocation_alignment = required->alignment;
  if (allocation_alignment < sizeof(void*))
    allocation_alignment = sizeof(void*);
  if (::posix_memalign(&memory, allocation_alignment,
                       required->backing_bytes) != 0)
    return 4;

  int result = 0;
  {
    auto root = ogi::borrowed_region<example_plan::storage_tag>::try_make(
        memory, required->backing_bytes, required->alignment, {0x2401});
    if (!root) {
      result = 5;
    } else {
      auto short_root = ogi::one_byte_short(*root);
      if (!short_root) {
        result = 6;
      } else {
        auto rejected = example_runtime::try_prepare(
            *short_root, plan,
            ogi::runtime_resource_budget::exact(*required));
        if (rejected ||
            rejected.error().stage !=
                ogi::runtime_prepare_stage::bind_backing ||
            rejected.error().resource !=
                ogi::resource_errc::insufficient_bytes) {
          result = 6;
        } else {
          auto runtime = example_runtime::try_prepare(
              *root, plan, ogi::runtime_resource_budget::exact(*required));
          if (!runtime) {
            result = 7;
          } else {
            auto started = runtime->start();
            if (!started) {
              if (!runtime->join()) result = 11;
              if (result == 0) result = 7;
            } else {
              auto sealed = runtime->seal();
              if (!sealed) {
                (void)runtime->stop();
                if (!runtime->join()) result = 11;
                if (result == 0) result = 7;
              } else {
                auto lifecycle = runtime->snapshot();
                auto observation = runtime->observability_snapshot();
                auto records_observation =
                    runtime->template component_snapshot<records_key>();
                auto const& static_plan = observation.resource_plan(
                    ogi::runtime_observed_resource::static_reservations);

                if (!check(lifecycle.planned == *required) ||
                    !check(lifecycle.actual == *required) ||
                    !check(lifecycle.unused_backing_bytes == 0) ||
                    !check(lifecycle.state ==
                           ogi::runtime_lifecycle_state::sealed) ||
                    !check(observation.validation.within_plan()) ||
                    !check(observation.epoch ==
                           ogi::runtime_observation_epoch::live) ||
                    !check(observation.static_reservations.current == 8) ||
                    !check(observation.static_reservations.capacity == 8) ||
                    !check(observation.static_reservations.high_water == 8) ||
                    !check(static_plan.planned_capacity == 8) ||
                    !check(static_plan.observed_capacity == 8) ||
                    !check(static_plan.within_plan()) ||
                    !check(records_observation.active) ||
                    !check(records_observation.has_primary) ||
                    !check(records_observation.primary.capacity == 3)) {
                  result = 8;
                }

                auto stopped = runtime->stop();
                auto joined = runtime->join();
                if (!stopped || !joined) {
                  result = 9;
                } else {
                  auto final = runtime->observability_snapshot();
                  if (!check(final.epoch ==
                             ogi::runtime_observation_epoch::
                                 final_before_component_destroy) ||
                      !check(final.lifecycle.state ==
                             ogi::runtime_lifecycle_state::joined) ||
                      !check(final.lifecycle.active_components == 0) ||
                      !check(final.validation.within_plan())) {
                    result = 10;
                  } else if (result == 0 && emit_tsv) {
                    ::printf(
                        "schema\tcomponents\trecords_bytes\t"
                        "records_alignment\tscratch_bytes\t"
                        "scratch_alignment\trecords_offset\t"
                        "scratch_offset\tcontrol_alignment\t"
                        "control_offset\tcontrol_bytes\tbacking_bytes\t"
                        "metadata_bytes\tvirtual_bytes\tcommitted_bytes\t"
                        "stack_bytes\tobject_count\tslot_count\t"
                        "internal_handles\texternal_admissions\t"
                        "live_current\tlive_capacity\tfinal_epoch\n"
                        "runtime_documentation_v1\t"
                        "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
                        "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
                        "%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t"
                        "final_before_component_destroy\n",
                        example_plan::component_count,
                        records.required.backing_bytes,
                        records.required.alignment,
                        scratch.required.backing_bytes,
                        scratch.required.alignment, (*layout)[0].offset,
                        (*layout)[1].offset,
                        alignof(example_runtime::core_type),
                        (*layout)[2].offset,
                        sizeof(example_runtime::core_type),
                        required->backing_bytes, required->metadata_bytes,
                        required->virtual_bytes, required->committed_bytes,
                        required->stack_bytes, required->object_count,
                        required->slot_count,
                        required->internal_kernel_handles,
                        required->external_kernel_admissions,
                        observation.static_reservations.current,
                        observation.static_reservations.capacity);
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  ::free(memory);
  return result;
}
