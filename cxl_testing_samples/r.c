#include <fcntl.h>   
#include <stdio.h>   
#include <string.h>  
#include <sys/mman.h> 
#include <unistd.h>  

#include <sys/mman.h>
#include <fcntl.h>

#define SERVER_ID 1 /* 0: writer, 1: reader */

#define cache_line_flush(addr) __asm__ __volatile__ ( \
    "clflushopt %0" \
    : "+m" (*(volatile char *)(addr)) \
    : \
    : "memory" \
)

int main() {
    const char *dax_device_path = "/dev/dax0.0"; 
    size_t mapping_size = 2 * 1024 * 1024; // 2 MiB, common DAX alignment
    // size_t mapping_size = 4096; // 4 KB

    // Open the DAX device
    int fd = open(dax_device_path, O_RDWR); // Open for read/write
    if (fd == -1) {
        perror("Error opening DAX device");
        return 1;
    }

    // 2. Memory-map the DAX device
    void *dax_addr = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (dax_addr == MAP_FAILED) {
        perror("Error memory-mapping DAX device");
        close(fd); // Close the fd if mmap fails
        return 1;
    } else {
        printf("DAX device just mapped at address %p\n", dax_addr);
    }
    
    // writing or reading
    if (SERVER_ID == 0) {
        printf("Data before writing: %d\n", *((int *)dax_addr));
        cache_line_flush(dax_addr);
        memset(dax_addr, 0, mapping_size);
        cache_line_flush(dax_addr);

        /* write data */
        *((int *)dax_addr) = 0x1234;
        cache_line_flush(dax_addr);
        printf("Data after writing completed: %d\n", *((int *)dax_addr));
    } else {
      /* reader, wait for initialization */
      sleep(5);
      cache_line_flush(dax_addr);

      /* wait for data */
      while (*((int *)dax_addr) == 0) {
        cache_line_flush(dax_addr);
      }

      printf("Data: %d\n", *((int *)dax_addr));
    }
    return 0; 
}