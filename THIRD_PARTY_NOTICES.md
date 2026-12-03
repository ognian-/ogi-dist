# Third-party notices

libogi is distributed under the BSD 2-Clause License except where a file
states a different license. The complete BSD text is in
`LICENSES/BSD-2-Clause.txt`.

## GCC libstdc++ `<meta>`

`cppmagic/include/meta` is an adapted, non-byte-identical version of GCC
libstdc++'s `libstdc++-v3/include/std/meta`:

- Copyright (C) 2025-2026 Free Software Foundation, Inc.
- Upstream: <https://gcc.gnu.org/git/gcc.git>
- Contemporaneous source-tree baseline:
  `54ddb5ff8b91bf518e69ed9221ed4530e7ad55af`
- Upstream source blob: `21a4df45bfc0ccc5eb777a8d879274f05f58dadb`
- Upstream content SHA-256:
  `d368e49966e65a0bce3cdcf38bbd0430b57100d21a09e40ba2e460c2db26b3f5`
- Last upstream change to that blob:
  `376d03b7b44da2328952f0212314a1f8e1241543`
- libogi import commit: `650f879afabab2aea3fb154a7fadcec76023357b`
- Imported blob: `b31e59117b24e2895bbe00844963d98afa0f9bda`
- Imported content SHA-256:
  `feadfc5ae9b1f94822235ec2498387c4dff84b85142be361ff5efd27790e19b4`
- Current adapted content SHA-256:
  `860539d9e6f75a30089aa25b02b1af87e792fdd415d82ce4ba26a2e3f300f5dd`
- Relationship: `adapted-not-byte-identical`
- License: GPL-3.0-or-later WITH GCC-exception-3.1

The source baseline is the last GCC tree commit preceding libogi's import
commit and is 44 minutes older than that import. Repository history proves the
tree/blob relationship and the subsequent adaptation, but does not prove the
original acquisition transport. A release therefore also requires the
maintainer's provenance attestation in the release sign-off record.

This file is part of the GNU ISO C++ Library. This library is free software;
you can redistribute it and/or modify it under the terms of the GNU General
Public License as published by the Free Software Foundation; either version 3,
or (at your option) any later version.

This library is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

Under Section 7 of GPL version 3, you are granted additional permissions
described in the GCC Runtime Library Exception, version 3.1, as published by
the Free Software Foundation.

The complete applicable texts are in `LICENSES/GPL-3.0-or-later.txt` and
`LICENSES/GCC-exception-3.1.txt`. The machine-checkable record is
`cmake/release/third-party-provenance.tsv`.

## Compiler runtime material

The intended SDK is header-only and contains no compiler runtime object,
archive, or DSO. Compiler helper objects linked into qualification consumers
are build dependencies, not distributed package contents. Their identities
and hashes belong in the selected toolchain lock and dependency evidence. If a
future package includes any such object, it must first receive its own row in
the provenance manifest and SBOM.
