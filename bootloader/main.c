#include "stm32l4xx.h"
#include "layout.h"
#include "verify_core.h"
#include "flash.h"
#include "uart.h"
#include "update.h"
#include "pubkey.h"

#define ENTRIES_PER_PAGE (PAGE_SIZE / 8u)
#define LOG_PAGE(i)      (ROLLBACK_ADDR + (i) * PAGE_SIZE)

/* ---------------- flash ECC errors ---------------- */

/* A half-programmed double word (power lost mid-write) fails ECC when read.
   On the L4 that raises an NMI. Count it, clear it, and let the code that
   was reading treat the data as invalid. */
static volatile uint32_t ecc_errors;

void NMI_Handler(void)
{
    if (FLASH->ECCR & FLASH_ECCR_ECCD) {
        FLASH->ECCR |= FLASH_ECCR_ECCD;           /* write 1 to clear */
        ecc_errors++;
        return;
    }
    for (;;) { }                                  /* any other NMI: stop */
}

/* ---------------- clocks ---------------- */

static void clock_80mhz(void)
{
    FLASH->ACR = (FLASH->ACR & ~FLASH_ACR_LATENCY) | FLASH_ACR_LATENCY_4WS
               | FLASH_ACR_PRFTEN | FLASH_ACR_ICEN | FLASH_ACR_DCEN;
    while ((FLASH->ACR & FLASH_ACR_LATENCY) != FLASH_ACR_LATENCY_4WS) { }

    RCC->PLLCFGR = RCC_PLLCFGR_PLLSRC_MSI
                 | (0u  << RCC_PLLCFGR_PLLM_Pos)
                 | (40u << RCC_PLLCFGR_PLLN_Pos)
                 | RCC_PLLCFGR_PLLREN;
    RCC->CR |= RCC_CR_PLLON;
    while (!(RCC->CR & RCC_CR_PLLRDY)) { }

    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_SW) | RCC_CFGR_SW_PLL;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_PLL) { }
}

static void clock_restore(void)
{
    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_SW) | RCC_CFGR_SW_MSI;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_MSI) { }

    RCC->CR &= ~RCC_CR_PLLON;
    while (RCC->CR & RCC_CR_PLLRDY) { }
    RCC->PLLCFGR = 0x00001000u;

    FLASH->ACR &= ~FLASH_ACR_LATENCY;
}

/* ---------------- LED and button ---------------- */

static void led_init(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN;
    GPIOA->MODER = (GPIOA->MODER & ~(3u << 10)) | (1u << 10);
}

static void fail_forever(void)
{
    for (;;) {
        GPIOA->ODR ^= (1u << 5);
        for (volatile uint32_t i = 0; i < 800000; i++) { }
    }
}

static int button_pressed(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOCEN;
    GPIOC->MODER &= ~(3u << 26);
    for (volatile uint32_t i = 0; i < 1000; i++) { }
    return (GPIOC->IDR & (1u << 13)) == 0;
}

/* ---------------- rollback floor: two-page log ---------------- */

typedef struct {
    uint32_t max;        /* highest valid entry in this page (0 if none) */
    uint32_t free_idx;   /* first erased entry; ENTRIES_PER_PAGE if full */
} page_scan;

static page_scan scan_page(uint32_t base)
{
    const volatile uint32_t *log = (const volatile uint32_t *)base;
    page_scan s = { 0u, ENTRIES_PER_PAGE };

    for (uint32_t i = 0; i < ENTRIES_PER_PAGE; i++) {
        uint32_t before = ecc_errors;
        uint32_t v  = log[2 * i];
        uint32_t nv = log[2 * i + 1];
        if (ecc_errors != before) continue;                 /* torn entry: skip */
        if (v == 0xFFFFFFFFu && nv == 0xFFFFFFFFu) { s.free_idx = i; break; }
        if (v == ~nv && v > s.max) s.max = v;               /* skip corrupt entries */
    }
    return s;
}

static uint32_t floor_read(void)
{
    page_scan p0 = scan_page(LOG_PAGE(0));
    page_scan p1 = scan_page(LOG_PAGE(1));
    return (p0.max > p1.max) ? p0.max : p1.max;
}

static int floor_raise(uint32_t version)
{
    page_scan s[2] = { scan_page(LOG_PAGE(0)), scan_page(LOG_PAGE(1)) };

    /* Active page = the one holding the current floor. On a tie, the one with room. */
    uint32_t act;
    if (s[0].max != s[1].max) act = (s[0].max > s[1].max) ? 0u : 1u;
    else                      act = (s[0].free_idx < ENTRIES_PER_PAGE) ? 0u : 1u;

    flash_unlock();
    int r;
    if (s[act].free_idx < ENTRIES_PER_PAGE) {
        r = flash_program_u64(LOG_PAGE(act) + 8u * s[act].free_idx, version, ~version);
    } else {
        /* Active page is full. Start the OTHER page and leave the active one
           untouched: if power fails between this erase and the write, the
           active page still holds the old floor. */
        uint32_t other = act ^ 1u;
        r = flash_erase_page(LOG_PAGE(other));
        if (r == 0) r = flash_program_u64(LOG_PAGE(other), version, ~version);
    }
    flash_lock();

    if (r == 0 && floor_read() < version) r = -1;
    return r;
}

/* ---------------- boot ---------------- */

static void jump_to(uint32_t vector_table)
{
    uint32_t sp = *(volatile uint32_t *)vector_table;
    uint32_t pc = *(volatile uint32_t *)(vector_table + 4);

    if (sp < 0x20000000u || sp > 0x20018000u) return;

    __disable_irq();
    SysTick->CTRL = 0;
    for (int i = 0; i < 8; i++) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }
    clock_restore();
    SCB->VTOR = vector_table;
    __DSB(); __ISB();
    __enable_irq();

    __asm volatile ("msr msp, %0\n\tbx %1" :: "r"(sp), "r"(pc));
}

static int slot_valid(uint32_t base, uint32_t min_version, img_info *info)
{
    uint32_t before = ecc_errors;
    int ok = img_verify((const uint8_t *)base, SLOT_SIZE, base,
                        min_version, PUBKEY, info) == IMG_OK;
    return ok && (ecc_errors == before);         /* any ECC error -> slot invalid */
}

static uint32_t select_slot(uint32_t floor, uint32_t *version)
{
    img_info a, b;
    int a_ok = slot_valid(SLOT_A_ADDR, floor, &a);
    int b_ok = slot_valid(SLOT_B_ADDR, floor, &b);

    if (a_ok && (!b_ok || a.version >= b.version)) { *version = a.version; return SLOT_A_ADDR; }
    if (b_ok)                                      { *version = b.version; return SLOT_B_ADDR; }
    *version = 0;
    return 0;
}

int main(void)
{
    led_init();
    GPIOA->ODR |= (1u << 5);
    clock_80mhz();

    uint32_t floor   = floor_read();
    uint32_t version = 0;
    uint32_t boot    = select_slot(floor, &version);

    if (button_pressed()) {
        uart_init();
        update_run(boot == SLOT_A_ADDR ? SLOT_B_ADDR : SLOT_A_ADDR, floor);
    }

    if (boot != 0) {
        if (version > floor) (void)floor_raise(version);
        GPIOA->ODR &= ~(1u << 5);
        jump_to(boot + IMG_HEADER_SIZE);
    }
    fail_forever();
}
