#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
analyzer=$script_dir/../bench/analyze_cdra_quiescent_release_ticket.sh
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ogi-cdra-ticket-analyzer.XXXXXX")
trap 'rm -r -- "$temporary_dir"' EXIT HUP INT TERM

valid=$temporary_dir/valid.tsv
summary=$temporary_dir/summary.tsv
comparisons=$temporary_dir/comparisons.tsv
assessment=$temporary_dir/assessment.tsv

cat > "$valid" <<'EOF'
comparison	pair	position	side	schema	workload	scale	variant	operations	elapsed_ns	prefix_leaves	tail_leaves	total_leaves	decision_released_leaves	decision_released_bytes	live_elements	operation_constructors	operation_copy_moves	operation_destructors	retained_pointer_failures	live_value_failures	allocation_calls	release_calls	ownership_validation_nodes	release_parent_nodes	claim_preflight_nodes	claim_commit_nodes	split_operations	coalesce_operations	generation_start	generation_end	generation_delta	ticket_refresh_attempts	ticket_refresh_successes	ticket_release_attempts	ticket_release_successes	ticket_fast_releases	ticket_stale_rejections	ticket_fallback_releases	ticket_target_state_reads	stale_mutations	full_recovery	checksum	timer_boundaries	allocator_bytes	ticket_bytes
hot_ticket_disabled	1	AB	A	cdra-quiescent-release-ticket-v1	hot	cache	ticket_packed	1	200	65	64	129	64	262144	17	0	0	0	0	0	1	1	0	2	15	15	7	1	3	5	2	0	0	1	1	1	0	0	1	0	1	51	2	296	32
hot_ticket_disabled	1	AB	B	cdra-quiescent-release-ticket-v1	hot	cache	disabled_packed	1	1000	65	64	129	64	262144	17	0	0	0	0	0	1	1	15	2	15	15	7	1	0	0	0	0	0	0	0	0	0	0	0	0	1	51	2	224	0
EOF

analyze() {
  CDRA_TICKET_TEST_SAMPLES=1 CDRA_TICKET_TEST_MATRIX=0 \
    "$analyzer" "$1" "$summary" "$comparisons" "$assessment"
}

analyze "$valid"
grep -q '^campaign[[:space:]]*eligible[[:space:]]' "$assessment"

expect_rejected() {
  input=$1
  if analyze "$input" >/dev/null 2>&1; then
    echo "release-ticket analyzer accepted invalid fixture: $input" >&2
    exit 1
  fi
}

schema_bad=$temporary_dir/schema-bad.tsv
sed '1s/^comparison/broken/' "$valid" > "$schema_bad"
expect_rejected "$schema_bad"

pointer_bad=$temporary_dir/pointer-bad.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $20 = 1 } { print }' "$valid" > "$pointer_bad"
expect_rejected "$pointer_bad"

generation_bad=$temporary_dir/generation-bad.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $32 = 1 } { print }' "$valid" > "$generation_bad"
expect_rejected "$generation_bad"

bytes_bad=$temporary_dir/bytes-bad.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $15 = 258048 } { print }' "$valid" > "$bytes_bad"
expect_rejected "$bytes_bad"

target_bad=$temporary_dir/target-bad.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $40 = 0 } { print }' "$valid" > "$target_bad"
expect_rejected "$target_bad"

timing_bad=$temporary_dir/timing-bad.tsv
awk -F '\t' -v OFS='\t' 'NR == 2 { $10 = 500 } { print }' "$valid" > "$timing_bad"
analyze "$timing_bad"
grep -q '^campaign[[:space:]]*stop[[:space:]]' "$assessment"

echo "CDRA release-ticket analyzer self-test passed"
