#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
  echo "usage: $0 OUTPUT_STEM" >&2
  exit 2
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
output_stem=$1
manifest=${output_stem}-manifest.tsv
cpus=${output_stem}-cpus.tsv
irqs=${output_stem}-irq-affinity.tsv
interrupts=${output_stem}-interrupts.txt
softirqs=${output_stem}-softirqs.txt

if [ -n "$(git -C "$repo_root" status --short)" ]; then
  echo "host inventory requires a clean source tree" >&2
  exit 2
fi

mkdir -p "$(dirname -- "$output_stem")"

read_first() {
  if [ -r "$1" ]; then
    value=$(sed -n '1p' "$1")
    if [ -n "$value" ]; then
      printf '%s\n' "$value"
    else
      printf 'empty\n'
    fi
  else
    printf 'unavailable\n'
  fi
}

tool_path() {
  command -v "$1" 2>/dev/null || printf 'unavailable\n'
}

writable() {
  if [ -e "$1" ] && [ -w "$1" ]; then
    printf 'yes\n'
  else
    printf 'no\n'
  fi
}

allowed=$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' /proc/self/status)
cgroup_path=$(sed -n 's/^0:://p' /proc/self/cgroup)
[ -n "$cgroup_path" ] || cgroup_path=unavailable

{
  printf 'metric\tvalue\n'
  printf 'schema\tcompiled-motif-host-inventory-v1\n'
  printf 'observed_utc\t%s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  printf 'source_head\t%s\n' "$(git -C "$repo_root" rev-parse HEAD)"
  printf 'uname\t%s\n' "$(uname -a)"
  printf 'boot_id\t%s\n' "$(read_first /proc/sys/kernel/random/boot_id)"
  printf 'kernel_cmdline\t%s\n' "$(read_first /proc/cmdline)"
  printf 'cgroup_path\t%s\n' "$cgroup_path"
  printf 'cgroup_filesystem\t%s\n' "$(stat -fc '%T' /sys/fs/cgroup 2>/dev/null || printf 'unavailable')"
  printf 'cgroup_controllers\t%s\n' "$(read_first /sys/fs/cgroup/cgroup.controllers)"
  printf 'cgroup_subtree_control\t%s\n' "$(read_first /sys/fs/cgroup/cgroup.subtree_control)"
  printf 'cgroup_cpu_max\t%s\n' "$(read_first /sys/fs/cgroup/cpu.max)"
  printf 'cpuset_cpus_effective\t%s\n' "$(read_first /sys/fs/cgroup/cpuset.cpus.effective)"
  printf 'cpuset_cpus_isolated\t%s\n' "$(read_first /sys/fs/cgroup/cpuset.cpus.isolated)"
  printf 'cpus_allowed_list\t%s\n' "$allowed"
  printf 'cpu_possible\t%s\n' "$(read_first /sys/devices/system/cpu/possible)"
  printf 'cpu_present\t%s\n' "$(read_first /sys/devices/system/cpu/present)"
  printf 'cpu_online\t%s\n' "$(read_first /sys/devices/system/cpu/online)"
  printf 'cpu_isolated\t%s\n' "$(read_first /sys/devices/system/cpu/isolated)"
  printf 'cpu_nohz_full\t%s\n' "$(read_first /sys/devices/system/cpu/nohz_full)"
  printf 'cpu_rcu_nocbs\t%s\n' "$(read_first /sys/devices/system/cpu/rcu_nocbs)"
  printf 'smt_control\t%s\n' "$(read_first /sys/devices/system/cpu/smt/control)"
  printf 'smt_active\t%s\n' "$(read_first /sys/devices/system/cpu/smt/active)"
  printf 'watchdog_cpumask\t%s\n' "$(read_first /proc/sys/kernel/watchdog_cpumask)"
  printf 'sched_rt_runtime_us\t%s\n' "$(read_first /proc/sys/kernel/sched_rt_runtime_us)"
  printf 'sched_autogroup_enabled\t%s\n' "$(read_first /proc/sys/kernel/sched_autogroup_enabled)"
  printf 'perf_event_paranoid\t%s\n' "$(read_first /proc/sys/kernel/perf_event_paranoid)"
  printf 'amd_pstate_status\t%s\n' "$(read_first /sys/devices/system/cpu/amd_pstate/status)"
  printf 'cpu_pressure\t%s\n' "$(read_first /proc/pressure/cpu)"
  printf 'loadavg\t%s\n' "$(read_first /proc/loadavg)"
  printf 'interrupts_readable\t%s\n' "$( [ -r /proc/interrupts ] && printf yes || printf no )"
  printf 'softirqs_readable\t%s\n' "$( [ -r /proc/softirqs ] && printf yes || printf no )"
  printf 'taskset\t%s\n' "$(tool_path taskset)"
  printf 'chrt\t%s\n' "$(tool_path chrt)"
  printf 'cpupower\t%s\n' "$(tool_path cpupower)"
  printf 'perf\t%s\n' "$(tool_path perf)"
  printf 'turbostat\t%s\n' "$(tool_path turbostat)"
  printf 'isolated_policy_writable\t%s\n' "$(writable /sys/devices/system/cpu/isolated)"
  printf 'watchdog_policy_writable\t%s\n' "$(writable /proc/sys/kernel/watchdog_cpumask)"
  printf 'cpu0_governor_writable\t%s\n' "$(writable /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)"
  printf 'cpu0_epp_writable\t%s\n' "$(writable /sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference)"
} > "$manifest"

printf 'cpu\tallowed\tonline\tpackage\tcore\tthread_siblings\tdriver\tgovernor\tenergy_preference\tmin_khz\tmax_khz\tcurrent_khz\tgovernor_writable\tepp_writable\n' > "$cpus"
for cpu_path in /sys/devices/system/cpu/cpu[0-9]*; do
  [ -d "$cpu_path" ] || continue
  cpu=${cpu_path##*cpu}
  case "$cpu" in *[!0-9]*|'') continue ;; esac
  if taskset -c "$cpu" true >/dev/null 2>&1; then cpu_allowed=yes; else cpu_allowed=no; fi
  online=yes
  if [ -e "$cpu_path/online" ]; then
    [ "$(read_first "$cpu_path/online")" = 1 ] || online=no
  fi
  frequency=$cpu_path/cpufreq
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$cpu" "$cpu_allowed" "$online" \
    "$(read_first "$cpu_path/topology/physical_package_id")" \
    "$(read_first "$cpu_path/topology/core_id")" \
    "$(read_first "$cpu_path/topology/thread_siblings_list")" \
    "$(read_first "$frequency/scaling_driver")" \
    "$(read_first "$frequency/scaling_governor")" \
    "$(read_first "$frequency/energy_performance_preference")" \
    "$(read_first "$frequency/scaling_min_freq")" \
    "$(read_first "$frequency/scaling_max_freq")" \
    "$(read_first "$frequency/scaling_cur_freq")" \
    "$(writable "$frequency/scaling_governor")" \
    "$(writable "$frequency/energy_performance_preference")" >> "$cpus"
done

printf 'irq\taffinity_list\teffective_affinity_list\tactions\n' > "$irqs"
for irq_path in /proc/irq/[0-9]*; do
  [ -d "$irq_path" ] || continue
  irq=${irq_path##*/}
  affinity=$(read_first "$irq_path/smp_affinity_list")
  effective=$(read_first "$irq_path/effective_affinity_list")
  actions=$(read_first "$irq_path/actions")
  printf '%s\t%s\t%s\t%s\n' "$irq" "$affinity" "$effective" "$actions"
done | sort -n -k1,1 >> "$irqs"

if [ -r /proc/interrupts ]; then
  cp /proc/interrupts "$interrupts"
else
  printf 'unavailable\n' > "$interrupts"
fi
if [ -r /proc/softirqs ]; then
  cp /proc/softirqs "$softirqs"
else
  printf 'unavailable\n' > "$softirqs"
fi

echo "compiled-motif host inventory recorded: $output_stem"
