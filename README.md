# Filesystem-SFS2

## Offline engineering handbook

The [Amiga SFS2 handbook](docs/SFS2.pdf) explores **Expanded object records**. Its 40 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [9f86eb71d646](https://github.com/Infiltrator-Projects/Filesystem-SFS2/tree/9f86eb71d6469cd65bf3f1e369e73edfdc66832e). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/SFS2.pdf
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

SmartFilesystem SFS2 (SFS\\2), not SFS0. This repository owns the format-specific implementation of `SFS2.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Native SFS2 allocation roots and redundant geometry must agree; reject inconsistent allocation roots before trusting the volume. The SFS2 reader and core remain format-specific.

## 3. Common V2 implementation and capabilities

The same self-contained SFS2.so handles hosted and Boot access. The offline writer accepts the 4096-byte formatter profile with both root copies, a leaf or two-level extent tree, one object-node leaf, the native recycled directory, ordinary files and nested directories. It uses 16-byte extent records and a 48-bit file length. It supports creation, range writes, ownership checks, file extent maps, allocation paging, relocation with optional free growth gaps and explicit recovery. Other layouts retain their existing reader support.

## 4. Integrity, mutation, allocation and recovery

The driver requires exclusive durable storage. It copies changed data to disjoint blocks and reads it back before publishing a native SFS transaction. It writes literal longword runs to TRST blocks that are free in both allocation maps. It flushes the transaction before publishing TRFA, applies the metadata and flushes it before restoring TROK. Recovery accepts only the bounded complete-block encoding. It reconciles directory entries, object ownership, hash chains, allocation and free counts before applying any changes. A damaged or unrecognised transaction is refused.

The writer translates UTF-8 to native single-byte names, including 0xA0 through 0xFF. Native limits are 107 bytes for names and 30 bytes for labels. The writer supports up to 120 ordinary objects, with one native hash table per directory. Root and nested directories grow into linked OBJC containers as names fill each block. Each continuation is checked against its owner, allocation bit and previous link. Removing entries releases unused slots in the same transaction. Moving a directory preserves the node numbers of all descendants. Directory removal requires an empty directory. Links, active recycling, alternative transaction encodings and general repair remain outside this profile. The native update tests cover two logical sector sizes, read-only refusal, corrupted log rejection and replay after reopening. They do not establish original Amiga OS interoperability or hardware power-loss safety.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/SFS2.so` and `/System/Resources/Manuals/Filesystems/SFS2.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Historical qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-SFS2/actions/runs/45516226055) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-SFS2/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](module/sfs2_module.c)
- [Native design](native/filesystems/sfs2/DESIGN.md)
- [Migration and source history](MIGRATION_STATUS.md)
- [Earlier compact edition drawing source](docs/SFS2.pdfstreams) and [PDF](docs/SFS2.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/SFS2-TECHNICAL-REFERENCE.md) adds field-level original-format guidance. The PDF and editable reference contain one integrated manual.

The offline writer supports regular-file rename, truncate and removal within the supported update profile. Release qualification exercises these operations on both installed builds with 512-byte and 4096-byte logical sectors.

## Extent tree updates

The writer uses the first native administration area. A full root leaf
splits into balanced leaves under the existing BNDC root. The first
branch starts at key zero. Each subsequent branch starts at its first
physical extent. The 16-byte records preserve the file's logical chain.
The administration bitmap, extent nodes, objects and changed allocation
maps share one transaction. After consolidation, an extent tree that fits
in the root releases its child slots back to the administration area.

The 25 optional admin blocks are shared by directory hashes, object containers and extent leaves. Empty directories allocate a hash only. With all objects in the first root container the writer handles up to 25 child leaves (6,375 extent records).
Further administration areas, deeper extent trees and arbitrary third-party layouts remain outside this write profile. Recovery checks the reconstructed
ownership graph before writing any replayed block.
