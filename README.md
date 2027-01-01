# Filesystem-FAT32

## Offline engineering handbook

The [FAT32 handbook](docs/FAT32.pdf) explores **A chained root directory**. Its 39 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [534d8c207785](https://github.com/Infiltrator-Projects/Filesystem-FAT32/tree/534d8c2077850410fb217b3806182b1afc81fe58). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/FAT32.pdf
cd study
unzip -q workshop.zip
sh run.sh
python3 construct.py empty
python3 construct.py example
cmp example.img specimen.img
```

The Python constructors use the recorded sector placements for this example. The separate compiled exercise calculates the layout through the formatter. Both work on new regular files without network access. See `START.txt` and `ORIGIN` in the attachment for prerequisites and source revisions.

## Mandatory original operating-system compatibility

**Modern implementation; original filesystem behaviour; complete native compatibility.** This is a binding engineering requirement for this provider, not a claim that qualification is already complete.

- The authoritative target is the original on-disk format and the original operating system(s) for each supported historical version and variant. Use original specifications, manuals, reference implementations and observed original-system behaviour; a modern driver or utility is an independent oracle, not a substitute for the original system.
- Media created or modified by the Common V2 provider must be recognised and usable by the original system, and original-system media must be usable by the provider. Verify bidirectional creation, reading, writing, modification, remounting and native checking/repair wherever applicable. For non-file formats, apply the equivalent native lifecycle and semantics.
- Preserve native signatures, structures, allocation rules, metadata, names, limits, feature flags, ordering, recovery semantics and variant boundaries. Implement every applicable original feature; do not invent unsupported features or silently substitute another format. Default to the original-compatible profile; later legitimate native variants must be explicitly selected where necessary.
- Better algorithms, caching, memory management, indexing, allocation and defragmentation are encouraged only when their externally observable behaviour and resulting media remain fully compatible. No private on-disk journals, reserved-field markers, proprietary extensions or modernised format semantics. Do not consume reserved space contrary to original rules.
- The production implementation remains the canonical Common V2 shared object; no kernel VFS/FUSE, external formatter or alternate production engine may substitute for it. External implementations may be used as independent test oracles only.
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, geometry, exact source revision, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


## 1. Purpose and format scope

Microsoft FAT32, with a chain-based root directory and 28 significant allocation-link bits. This repository owns the format-specific implementation of `FAT32.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Validate BPB geometry, root cluster, FAT boundaries and active/mirrored FAT policy. Classify FAT32 from the actual cluster population. Preserve the upper reserved nibble when changing FAT entries; treat FSInfo free-count and next-free values as advisory. Ordinary directory file length is 32-bit. Directory rename must preserve ancestry and avoid cycles.

## 3. Common V2 implementation and capabilities

The native hosted Common V2 provider exposes CORE probe, mount/unmount, stat, list, read, write, create, remove, rename and truncate; VOLUME query, label retrieval/update, sync, format, check and repair; ALLOCATION map, native DEFRAG operations and a default format profile. The read-only firmware profile excludes hosted mutation. The hosted FatFs engine supports one mounted volume per loaded image. Native namespace and capacity errors are preserved; qualification of each native operation and consumer is separate. The canonical entry point is `infiltrator_filesystem_api_v2`. Consumers must negotiate the actual profile and operation masks and use bounded, partition-relative host I/O. A source-level callback does not by itself establish that every format variant or host profile is qualified.

## 4. Integrity, mutation, allocation and recovery

A backup boot sector or mirrored FAT is not a journal. Preserve all allocation references during relocation and verify payload and target identity before recovery. The legacy validation record includes OVMF handoff and dedicated Defragmenter recovery tests; physical-media crash safety and generic kernel-side SO mounting remain separate. For destructive operations, require the applicable exclusive writable host, durability contract and format-specific validation. Never silently substitute a kernel or FUSE driver or treat a rejected or unavailable operation as success. Preserve original disk-format semantics; relocation and recovery are separate from ordinary file I/O.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/FAT32.so` and `/System/Resources/Manuals/Filesystems/FAT32.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-FAT32/actions/runs/45519961986) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-FAT32/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](native/filesystems/fat32/portable/fat32_portable_module.c)
- [Native design or source provenance](docs/VALIDATION.md)
- [Migration and source history](MIGRATION-PROVENANCE.md)
- [Earlier compact edition drawing source](docs/FAT32.pdfstreams) and [PDF](docs/FAT32.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)
- [One-module architecture](docs/ONE_MODULE_END_STATE.md)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/FAT32-TECHNICAL-REFERENCE.md) is the unified technical manual; worked examples are integrated into the appropriate chapters.

The hosted module, firmware carrier and native installer compile from the same pinned Libraries gitlink. The normal build initialises it. GitHub source archives fetch the identical commit recorded in `standalone/COMMON_REVISION`.
