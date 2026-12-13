// Test of the cheshire_v2 board: UART, SoC registers, CLINT, iDMA (1D and 2D copies through
// the cached and uncached SPM windows), caches.

#include <stdint.h>

#define UART_BASE      0x03002000
#define REGS_BASE      0x03000000
#define CLINT_BASE     0x02040000
#define IDMA_BASE      0x01000000
#define SPM_BASE       0x10000000
#define SPM_UNCACHED   0x14000000

#define REG8(addr) (*(volatile uint8_t *)(uintptr_t)(addr))
#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define REG64(addr) (*(volatile uint64_t *)(uintptr_t)(addr))

// iDMA register front-end idma_reg64_2d
#define IDMA_SRC_ADDR  0x00
#define IDMA_DST_ADDR  0x08
#define IDMA_NUM_BYTES 0x10
#define IDMA_CONF      0x18
#define IDMA_NEXT_ID   0x28
#define IDMA_DONE      0x30
#define IDMA_STRIDE_SRC 0x38
#define IDMA_STRIDE_DST 0x40
#define IDMA_NUM_REPS  0x48
#define IDMA_CONF_2D   (1 << 1)

#define NB_WORDS 256

extern char _start;

static uint32_t src[NB_WORDS] __attribute__((aligned(64)));
static uint32_t dst[NB_WORDS] __attribute__((aligned(64)));

static void putc_uart(char c)
{
    // 8-bit registers at a 4-byte stride, as the Cheshire runtime accesses them
    while ((REG8(UART_BASE + (5 << 2)) & 0x20) == 0);
    REG8(UART_BASE) = c;
}

static void puts_uart(const char *s)
{
    while (*s) putc_uart(*s++);
}

static void puthex(uint64_t v)
{
    puts_uart("0x");
    for (int i = 60; i >= 0; i -= 4) putc_uart("0123456789abcdef"[(v >> i) & 0xf]);
}

static uint64_t dma_copy(uint64_t dst, uint64_t src, uint64_t size, uint64_t dst_stride,
    uint64_t src_stride, uint64_t reps)
{
    REG64(IDMA_BASE + IDMA_SRC_ADDR) = src;
    REG64(IDMA_BASE + IDMA_DST_ADDR) = dst;
    REG64(IDMA_BASE + IDMA_NUM_BYTES) = size;
    REG64(IDMA_BASE + IDMA_STRIDE_SRC) = src_stride;
    REG64(IDMA_BASE + IDMA_STRIDE_DST) = dst_stride;
    REG64(IDMA_BASE + IDMA_NUM_REPS) = reps;
    REG64(IDMA_BASE + IDMA_CONF) = reps > 1 ? IDMA_CONF_2D : 0;
    uint64_t id = REG64(IDMA_BASE + IDMA_NEXT_ID);
    while (REG64(IDMA_BASE + IDMA_DONE) != id);
    return id;
}

int main(void)
{
    int errors = 0;

    puts_uart("Hello from Cheshire\n");

    // The boot ROM jumped to the entry point given by PLATFORM_ROM
    if (REG32(REGS_BASE + 0x48) != (uint32_t)(uintptr_t)&_start)
    {
        puts_uart("Wrong PLATFORM_ROM\n");
        errors++;
    }

    // The CLINT time runs
    uint64_t t0 = REG64(CLINT_BASE + 0xbff8);
    for (volatile int i = 0; i < 1000; i++);
    uint64_t t1 = REG64(CLINT_BASE + 0xbff8);
    if (t1 <= t0)
    {
        puts_uart("CLINT time does not run\n");
        errors++;
    }

    // 1D copy from the DRAM to the SPM, checked through the uncached window. The D$ is
    // write-through: the fence makes the stores reach the DRAM before the copy.
    for (int i = 0; i < NB_WORDS; i++) src[i] = 0x12345678u * (uint32_t)(i + 1);
    asm volatile ("fence" ::: "memory");
    dma_copy(SPM_BASE, (uintptr_t)src, NB_WORDS * 4, 0, 0, 1);
    for (int i = 0; i < NB_WORDS; i++)
    {
        if (REG32(SPM_UNCACHED + i * 4) != src[i]) errors++;
    }

    // 2D copy back to the DRAM, every other block of 16 bytes, read by the core through
    // the D$ (dst was never read, so it is not cached)
    dma_copy((uintptr_t)dst, SPM_BASE, 16, 16, 32, NB_WORDS * 4 / 32);
    for (int i = 0; i < NB_WORDS / 2; i++)
    {
        uint32_t expected = src[(i / 4) * 8 + (i % 4)];
        if (dst[i] != expected) errors++;
    }

    puts_uart("Errors: ");
    puthex(errors);
    puts_uart("\n");

    return errors;
}
