import mmap, os

fd = os.open('/dev/dax0.0', os.O_RDWR)
size = 137438953472  # from daxctl list

chunk = 1024 * 1024 * 1024  # 1 GiB chunks
offset = 0

while offset < size:
    this_len = min(chunk, size - offset)
    m = mmap.mmap(fd, this_len, flags=mmap.MAP_SHARED,
                  prot=mmap.PROT_READ | mmap.PROT_WRITE,
                  offset=offset)
    m[:] = b'\x00' * this_len
    m.close()
    offset += this_len
    print("wiped", offset, "of", size, "bytes")

os.close(fd)
print("done")