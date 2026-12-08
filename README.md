# LuciX

LuciX extends the Lustre 2.16 metadata service with CXL shared memory. Metadata servers publish metadata records in a shared table that any server can read, and each server keeps a private redo log in CXL memory.

## Main components

- `lustre/obdclass/cxl_xattr.c`, `lustre/include/cxl_xattr.h`: shared metadata table and validated reads
- `lustre/obdclass/fid_cxl_alloc.c`, `lustre/include/fid_cxl_alloc.h`: CXL memory management
- `lustre/osd-zfs/osd_cxl_wal.c`, `lustre/osd-zfs/osd_cxl_wal.h`: private redo log
- `lustre/osd-zfs/osd_object.c`: log append on synchronous updates, and log replay
- `lustre/mdd/mdd_object.c`, `lustre/mdd/mdd_dir.c`: hooks that publish shared records
- `lustre/mdt/mdt_handler.c`: whole-path lookup handling
- `tests/cxl-path-resolve`, `tests/cxl-wal`, `tests/durable-wal-redo`: test scripts

## Build

Use a prepared Linux kernel build tree and OpenZFS 2.3.3 on the servers, and install the standard Lustre build dependencies. Build separately on each server and client.

    sh autogen.sh

Metadata and object-storage servers:

    ./configure --enable-server --disable-ldiskfs \
      --with-linux=/path/to/kernel-build \
      --with-zfs=/path/to/zfs-build
    make -j"$(nproc)"
    sudo make install
    sudo depmod -a

Clients:

    ./configure --disable-server --enable-client \
      --with-linux="/lib/modules/$(uname -r)/build" \
      --with-linux-obj="/lib/modules/$(uname -r)/build"
    make -j"$(nproc)"
    sudo make install
    sudo depmod -a

The original Lustre documentation is in `README`.
