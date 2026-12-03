BEGIN {
  FS = "\t"
  expected_header = "schema\tcomponents\trecords_bytes\trecords_alignment\t" \
                    "scratch_bytes\tscratch_alignment\trecords_offset\t" \
                    "scratch_offset\tcontrol_alignment\tcontrol_offset\t" \
                    "control_bytes\tbacking_bytes\tmetadata_bytes\t" \
                    "virtual_bytes\tcommitted_bytes\tstack_bytes\t" \
                    "object_count\tslot_count\tinternal_handles\t" \
                    "external_admissions\tlive_current\tlive_capacity\t" \
                    "final_epoch"
}

function fail(message) {
  print "runtime documentation witness: " message > "/dev/stderr"
  errors = 1
}

function aligned(value, alignment) {
  return int((value + alignment - 1) / alignment) * alignment
}

function power_of_two(value) {
  if (value < 1 || value != int(value)) return 0
  while (value > 1) {
    if (value % 2 != 0) return 0
    value /= 2
  }
  return 1
}

NR == 1 {
  if ($0 != expected_header) fail("schema header mismatch")
  next
}

NR == 2 {
  rows++
  if (NF != 23) fail("expected 23 fields")
  if ($1 != "runtime_documentation_v1") fail("schema mismatch")
  if ($2 != 2) fail("component count mismatch")
  if ($3 != 192 || $4 != 64) fail("records requirement mismatch")
  if ($5 != 257 || $6 != 256) fail("scratch requirement mismatch")
  if ($7 != 0) fail("first child must begin at zero")
  if ($8 != aligned($7 + $3, $6)) fail("scratch alignment formula mismatch")
  if (!power_of_two($9)) fail("invalid control alignment")
  if ($10 != aligned($8 + $5, $9)) fail("control alignment formula mismatch")
  if ($11 <= 0 || $12 != $10 + $11) fail("root byte formula mismatch")
  if ($13 != 64 + 65 + $11) fail("metadata sum mismatch")
  if ($14 != 128) fail("virtual-byte sum mismatch")
  if ($15 != 96) fail("committed-byte sum mismatch")
  if ($16 != 32 + 64) fail("stack-byte sum mismatch")
  if ($17 != 2 + 1 + $2 + 1) fail("object sum mismatch")
  if ($18 != 8) fail("slot sum mismatch")
  if ($19 != 1 + 2) fail("internal-handle sum mismatch")
  if ($20 != 3) fail("external-admission sum mismatch")
  if ($21 != 8 || $22 != 8)
    fail("slot/observation sum mismatch")
  if ($23 != "final_before_component_destroy") fail("final epoch mismatch")
  next
}

{ fail("unexpected extra row") }

END {
  if (NR != 2 || rows != 1) fail("expected header and one witness row")
  exit errors ? 1 : 0
}
