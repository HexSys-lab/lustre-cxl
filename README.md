# LuX: Coordinating File System Metadata through Shared CXL Memory

[![Artifact: LuX](https://img.shields.io/badge/artifact-LuX-7357a6)](#artifact-status)
[![Base: Lustre 2.16](https://img.shields.io/badge/base-Lustre%202.16-176b87)](#provenance-and-license)
[![License: See COPYING](https://img.shields.io/badge/license-see%20COPYING-blue)](COPYING)

[Overview](#overview) · [Paper](#paper) · [Code map](#code-map) · [Building](#building) · [Artifact status](#artifact-status) · [Citation](#citation)

**LuX coordinates distributed file-system metadata through real shared CXL memory.** Built on Lustre 2.16, it combines shared metadata records for server-side path resolution with private write-ahead logs (WALs) for metadata updates. This repository provides the LuX research artifact.

**Alvaro Martin Grande¹ · Duo Zhang² · Younghoon Min² · Jongryool Kim² · Lipeng Wan³ · Jie Ren¹**

¹ College of William & Mary &nbsp; ² SK hynix &nbsp; ³ Georgia State University

## Overview

Distributed file systems partition metadata across metadata servers (MDSs). This distributes work, but an uncached path can still require dependent RPCs as the client discovers successive components. Synchronous metadata updates face another delay: waiting for the backend storage transaction to commit.

The full LuX configuration combines two complementary mechanisms:

| Mechanism | Approach | Benefit |
| --- | --- | --- |
| **Shared metadata and whole-path resolution** | Metadata owners publish records in shared CXL memory. A resolving MDS reads the records needed to walk a path across metadata partitions. | Reduce intermediate owner RPCs when the required records are available and valid. |
| **Private metadata redo logs** | Each metadata target (MDT) has a separate CXL-resident log. The OSD-ZFS synchronization path appends attribute records before the ZFS transaction group commits. | Allow synchronous metadata updates to complete before the backend storage transaction commits, under the paper's persistence model. |

![LuX architecture showing shared CXL metadata and MDS WAL](Documentation/lux-architecture-white.png)

The paper's design keeps the existing MDS owner as the writer of each shared record. It targets devices without inter-host hardware cache coherence or reliable cross-host atomic operations, using explicit cache maintenance and reader validation. The system retains Lustre's metadata ownership and storage backend; shared records accelerate reads, while private logs decouple acknowledgement from backend commit.

## Paper

**LuX: Coordinating File System Metadata through Shared CXL Memory**

 The public paper link will be added when available; author and software-citation details are provided [below](#citation).

### Evaluation highlights

The evaluation on the SK hynix cluster compares LuX with unmodified Lustre baselines. The manuscript reports:

| Experiment | Reported result | Context |
| --- | --- | --- |
| Cold-path resolution | **4.7–12.9× lower latency** | Depths 2–8; all required shared records available; resolution-only configuration. |
| File creation with per-file `fsync` | **Up to 3.1× higher throughput** | Metadata creation workload reported in the manuscript. |
| Read-heavy metadata workload | **8.1× higher throughput** | Stat-only workload with 192 clients. |

The reported testbed uses two MDSs, one object storage server (OSS), four client nodes, and a real 128 GB FPGA-based CXL 2.0 Type 3 shared-memory device. Its software is CentOS Stream 9 with Lustre 2.16 and OSD-ZFS, communicating over LNet/TCP on 1 GbE. The experiments inject 300 ns of additional memory-access latency to model persistent-memory access costs; this does not demonstrate power-failure persistence of the device.

## Code map

This is a full Lustre source tree containing the LuX changes.

| Location | Role |
| --- | --- |
| [`lustre/obdclass/cxl_xattr.c`](lustre/obdclass/cxl_xattr.c) | Shared metadata cache, directory-entry records, path resolver, publication controls, and counters. |
| [`lustre/include/cxl_xattr.h`](lustre/include/cxl_xattr.h) | Record formats and interfaces for shared xattrs, attributes, and directory entries. |
| [`lustre/obdclass/fid_cxl_alloc.c`](lustre/obdclass/fid_cxl_alloc.c) | CXL memory mapping and allocation, plus DRAM fallback paths. |
| [`lustre/include/cacheline.h`](lustre/include/cacheline.h) | Cache-maintenance and ordering helpers. |
| [`lustre/mdt/mdt_handler.c`](lustre/mdt/mdt_handler.c) | MDT request handling for whole-path resolution. |
| [`lustre/osd-zfs/osd_cxl_wal.c`](lustre/osd-zfs/osd_cxl_wal.c) and [header](lustre/osd-zfs/osd_cxl_wal.h) | Per-MDT log regions, append/trim operations, record validation, and recovery counters. |
| [`lustre/osd-zfs/osd_object.c`](lustre/osd-zfs/osd_object.c) | OSD synchronization integration and attribute replay. |
| [`lustre/tests/`](lustre/tests/) and [`lustre-iokit/`](lustre-iokit/) | Inherited Lustre test suites and I/O tools. |

## Scope and system assumptions

- **Metadata scope.** LuX accelerates metadata resolution and synchronization. File contents and their synchronization continue through Lustre's existing data path.
- **Shared-memory visibility.** The target hardware provides neither inter-host cache coherence nor reliable cross-host atomic operations. The design uses explicit cache maintenance and record validation. Its visibility-delay bound is an empirical assumption for the evaluated device, not a CXL architectural guarantee.
- **Per-record consistency.** Validation accepts one complete version of each record. Records encountered during a path walk need not describe the namespace at the same instant.
- **Owner requests.** A full-hit walk avoids intermediate owner RPCs when shared records suffice for permission checks. Missing or invalid records and ACL checks can require owner requests.
- **Recovery model and capacity.** The paper assumes fail-stop metadata servers and shared-memory contents that survive an MDS crash and reboot. Power loss to that memory is outside its recovery model. Finite log capacity bounds the uncommitted work that can be acknowledged before backend commits reclaim space.

## Building

Use a prepared Linux kernel build tree and compatible OpenZFS development/build artifacts on servers. Install the standard Lustre build dependencies before compiling. Build separately on each server and client.

```bash
git clone https://github.com/HexSys-lab/lustre-cxl.git
cd lustre-cxl
sh autogen.sh
```

**Metadata and object-storage servers:** replace the example paths with your prepared kernel and OpenZFS trees.

```bash
./configure --enable-server --disable-ldiskfs \
  --with-linux=/path/to/kernel-build \
  --with-zfs=/path/to/zfs-build &&
make -j"$(nproc)" &&
sudo make install &&
sudo depmod -a
```

**Clients:** use the build tree for the running client kernel.

```bash
./configure --disable-server --enable-client \
  --with-linux="/lib/modules/$(uname -r)/build" \
  --with-linux-obj="/lib/modules/$(uname -r)/build" &&
make -j"$(nproc)" &&
sudo make install &&
sudo depmod -a
```

For an already provisioned filesystem, mount the MGS first, then the MDTs and OSTs on their respective servers. For example, `sudo mount -t lustre POOL/DATASET /mnt/TARGET` mounts an existing ZFS-backed target. On a client, substitute your MGS NID and filesystem name:

```bash
sudo modprobe lustre
sudo lnetctl lnet configure --all
sudo mkdir -p /mnt/lustre
sudo mount -t lustre '<mgs-address>@tcp:/<filesystem-name>' /mnt/lustre
lfs df -h /mnt/lustre
```

These commands assume the kernel, OpenZFS, LNet, and storage targets have been provisioned for the deployment. See the preserved [Lustre README](README) for upstream setup documentation.

## Artifact status

LuX is based on **Lustre 2.16**. System compilation and evaluation were completed using the **SK hynix cluster** discussed above, with both path resolution and WAL available in the full LuX configuration.

| Validation | Status |
| --- | --- |
| Source distribution and required CXL sources | Passed |
| Server and client compilation | Passed |
| Runtime and recovery tests | Passed |
| Performance evaluation | Completed; summarized above |

## Citation

If you use LuX, please cite the research artifact and identify the commit or release used in your experiments:

```bibtex
@misc{martingrande2026lux,
  author       = {Martin Grande, Alvaro and Zhang, Duo and Min, Younghoon and
                  Kim, Jongryool and Wan, Lipeng and Ren, Jie},
  title        = {{LuX}: Coordinating File System Metadata through Shared {CXL} Memory},
  year         = {2026},
  howpublished = {Research software},
  url          = {https://github.com/HexSys-lab/lustre-cxl}
}
```

A machine-readable [CITATION.cff](CITATION.cff) is included. The paper's arXiv identifier will be added when available.

## Provenance and license

LuX extends [Lustre 2.16](https://www.lustre.org/) with shared CXL metadata resolution and private metadata logs. This repository publishes a source snapshot of it.

The project retains Lustre's licensing terms, copyright notices, and attribution. The root [LICENSE](LICENSE) contains the GNU GPL version 2 text. [COPYING](COPYING) defines the applicable Lustre terms, including the Linux syscall exception for kernel modules; [LICENSES/](LICENSES/) and individual file notices retain other applicable licenses.

The original [Lustre README](README) and upstream documentation are preserved. Report LuX bugs and reproducibility questions through the [issue tracker](https://github.com/HexSys-lab/lustre-cxl/issues). For security reports, follow the [LuX security policy](.github/SECURITY.md).
