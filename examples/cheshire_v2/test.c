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

// iDMA 0.6 register front-end idma_reg64_2d (sw/include/regs/idma.h of Cheshire): 32-bit
// registers, the 64-bit ones as low/high pairs written with one 64-bit access
#define IDMA_CONF          0x00
#define IDMA_NEXT_ID_0     0x44
#define IDMA_DONE_ID_0     0x84
#define IDMA_DST_ADDR      0xd0
#define IDMA_SRC_ADDR      0xd8
#define IDMA_LENGTH        0xe0
#define IDMA_DST_STRIDE_2  0xe8
#define IDMA_SRC_STRIDE_2  0xf0
#define IDMA_REPS_2        0xf8
#define IDMA_CONF_ENABLE_ND (1 << 10)

// Cheshire SoC registers
#define REGS_RTC_FREQ      0x44
#define REGS_PLATFORM_ROM  0x48
#define REGS_HW_FEATURES   0x50
#define REGS_LLC_SIZE      0x54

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
    REG64(IDMA_BASE + IDMA_LENGTH) = size;
    REG32(IDMA_BASE + IDMA_CONF) = reps > 1 ? IDMA_CONF_ENABLE_ND : 0;
    REG64(IDMA_BASE + IDMA_SRC_STRIDE_2) = src_stride;
    REG64(IDMA_BASE + IDMA_DST_STRIDE_2) = dst_stride;
    REG64(IDMA_BASE + IDMA_REPS_2) = reps;
    // Reading NEXT_ID launches the transfer and gives its id
    uint32_t id = REG32(IDMA_BASE + IDMA_NEXT_ID_0);
    while (REG32(IDMA_BASE + IDMA_DONE_ID_0) != id);
    return id;
}

// Writes back and invalidates the lines of the D$ holding [buf, buf + size): a cbo.flush
// (Zicbom, encoded with .insn for the toolchains without it) per 16-byte line, then a fence
// for the stores before
static void dcache_flush(volatile void *buf, uintptr_t size)
{
    for (uintptr_t line = (uintptr_t)buf & ~15UL; line < (uintptr_t)buf + size; line += 16)
    {
        asm volatile (".insn i 0x0F, 2, x0, %0, 2" :: "r"(line) : "memory");
    }
    asm volatile ("fence" ::: "memory");
}

int main(void)
{
    int errors = 0;

    puts_uart("Hello from Cheshire\n");

    // The SoC registers: the entry point (where the boot ROM would jump), the RTC
    // frequency, the units of the default configuration (boot ROM, LLC, UART, DMA) and the
    // LLC size (128 KB)
    if (REG32(REGS_BASE + REGS_PLATFORM_ROM) != (uint32_t)(uintptr_t)&_start)
    {
        puts_uart("Wrong PLATFORM_ROM\n");
        errors++;
    }
    if (REG32(REGS_BASE + REGS_RTC_FREQ) != 32768 ||
        REG32(REGS_BASE + REGS_HW_FEATURES) != 0x47 ||
        REG32(REGS_BASE + REGS_LLC_SIZE) != 0x20000)
    {
        puts_uart("Wrong SoC registers\n");
        errors++;
    }

    // The CLINT time runs, on the 32768 Hz RTC: one tick every ~6100 cycles at 200 MHz
    uint64_t t0 = REG64(CLINT_BASE + 0xbff8);
    uint64_t t1 = t0;
    for (int i = 0; i < 100000 && t1 == t0; i++) t1 = REG64(CLINT_BASE + 0xbff8);
    if (t1 <= t0)
    {
        puts_uart("CLINT time does not run\n");
        errors++;
    }

    // 1D copy from the DRAM to the SPM, checked through the uncached window. The source is
    // written back before the copy: the D$ (the HPDcache) is write-back and a fence does not
    // flush it
    for (int i = 0; i < NB_WORDS; i++) src[i] = 0x12345678u * (uint32_t)(i + 1);
    dcache_flush(src, NB_WORDS * 4);
    dma_copy(SPM_BASE, (uintptr_t)src, NB_WORDS * 4, 0, 0, 1);
    for (int i = 0; i < NB_WORDS; i++)
    {
        if (REG32(SPM_UNCACHED + i * 4) != src[i]) errors++;
    }

    // 2D copy back to the DRAM, every other block of 16 bytes, read by the core through
    // the D$: dst is flushed first, its lines being in the D$ (zeroed by crt0), so that the
    // core reads what the copy wrote
    dcache_flush(dst, NB_WORDS * 4 / 2);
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
