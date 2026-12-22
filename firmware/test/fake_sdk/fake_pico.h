// Just enough of the Pico SDK to run lcd.c on a PC (see test_lcd.c, which
// implements the functions declared here). All other SDK headers lead here.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef unsigned int uint;
typedef volatile uint8_t io_rw_8;
typedef volatile uint32_t io_rw_32;

#define tight_loop_contents() fake_idle()
#define __dmb() ((void)0)
void fake_idle(void);  // called while lcd.c waits for something
uint get_core_num(void);
void sleep_ms(uint32_t ms);
uint32_t time_us_32(void);

enum { clk_sys };
uint32_t clock_get_hz(int clock);

// Spinlock, interrupts
typedef int spin_lock_t;
int spin_lock_claim_unused(bool required);
spin_lock_t *spin_lock_init(uint num);
uint32_t spin_lock_blocking(spin_lock_t *lock);
void spin_unlock(spin_lock_t *lock, uint32_t saved);
enum { DMA_IRQ_0 };
void irq_set_exclusive_handler(uint num, void (*handler)(void));
void irq_set_enabled(uint num, bool enabled);

// GPIO
enum { GPIO_OUT = 1, GPIO_FUNC_SPI = 1, GPIO_DRIVE_STRENGTH_12MA = 3, GPIO_SLEW_RATE_FAST = 1 };
void gpio_init(uint pin);
void gpio_set_dir(uint pin, bool out);
void gpio_put(uint pin, bool level);
void gpio_set_function(uint pin, int function);
void gpio_set_drive_strength(uint pin, int strength);
void gpio_set_slew_rate(uint pin, int rate);

// DMA
enum { DMA_SIZE_8, DMA_SIZE_16 };
typedef struct {
    int size;
    bool read_increment, write_increment;
} dma_channel_config;
extern struct fake_dma {
    uint32_t ints0;
} *dma_hw;
int dma_claim_unused_channel(bool required);
dma_channel_config dma_channel_get_default_config(uint channel);
void channel_config_set_transfer_data_size(dma_channel_config *c, int size);
void channel_config_set_dreq(dma_channel_config *c, uint dreq);
void channel_config_set_read_increment(dma_channel_config *c, bool on);
void channel_config_set_write_increment(dma_channel_config *c, bool on);
void dma_channel_configure(uint channel, const dma_channel_config *c, volatile void *to, const volatile void *from,
                           uint32_t count, bool start);
uint32_t dma_encode_transfer_count(uint32_t count);
void dma_channel_acknowledge_irq0(uint channel);
void dma_channel_set_irq0_enabled(uint channel, bool enabled);

static inline void hw_write_masked(io_rw_32 *reg, uint32_t value, uint32_t mask) { *reg = (*reg & ~mask) | (value & mask); }

// PIO
typedef struct {
    uint32_t txf[4], fdebug;
    struct {
        uint32_t shiftctrl;
    } sm[4];
} fake_pio_t;
typedef volatile fake_pio_t *PIO;
extern fake_pio_t fake_pio;
#define pio0 (&fake_pio)
enum { pio_pins, PIO_FIFO_JOIN_TX, PIO_FDEBUG_TXSTALL_LSB = 24, PIO_SM0_SHIFTCTRL_PULL_THRESH_LSB = 25 };
#define PIO_SM0_SHIFTCTRL_PULL_THRESH_BITS (31u << PIO_SM0_SHIFTCTRL_PULL_THRESH_LSB)
typedef struct {
    const uint16_t *instructions;
    uint8_t length;
    int8_t origin;
} pio_program_t;
typedef struct {
    uint threshold;
} pio_sm_config;
// Real encodings, so the test can check the timing.
static inline uint pio_encode_out(int dest, uint n) { return 0x6000u | (uint)dest << 5 | n; }
static inline uint pio_encode_nop(void) { return 0xA042u; }
static inline uint pio_encode_sideset(uint bits, uint value) { return value << (13 - bits); }
static inline uint pio_encode_delay(uint cycles) { return cycles << 8; }
int pio_add_program(PIO pio, const pio_program_t *program);
int pio_claim_unused_sm(PIO pio, bool required);
pio_sm_config pio_get_default_sm_config(void);
void sm_config_set_wrap(pio_sm_config *c, uint target, uint wrap);
void sm_config_set_sideset(pio_sm_config *c, uint bits, bool optional, bool pindirs);
void sm_config_set_sideset_pins(pio_sm_config *c, uint pin);
void sm_config_set_out_pins(pio_sm_config *c, uint pin, uint count);
void sm_config_set_fifo_join(pio_sm_config *c, int join);
void sm_config_set_out_shift(pio_sm_config *c, bool right, bool autopull, uint threshold);
void pio_sm_set_pins_with_mask(PIO pio, uint sm, uint32_t values, uint32_t mask);
void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin, uint count, bool out);
void pio_gpio_init(PIO pio, uint pin);
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *c);
void pio_sm_set_enabled(PIO pio, uint sm, bool enabled);
void pio_sm_restart(PIO pio, uint sm);
uint pio_get_dreq(PIO pio, uint sm, bool tx);
bool pio_sm_is_tx_fifo_full(PIO pio, uint sm);
bool pio_sm_is_tx_fifo_empty(PIO pio, uint sm);

// Hardware SPI
typedef struct {
    uint32_t dr, icr;
} spi_inst_t;
extern spi_inst_t fake_spi;
#define spi0 (&fake_spi)
enum { SPI_CPOL_0, SPI_CPOL_1, SPI_CPHA_0 = 0, SPI_CPHA_1, SPI_MSB_FIRST = 1, SPI_SSPICR_RORIC_BITS = 1 };
uint spi_init(spi_inst_t *spi, uint hz);
void spi_set_format(spi_inst_t *spi, uint bits, int cpol, int cpha, int order);
static inline spi_inst_t *spi_get_hw(spi_inst_t *spi) { return spi; }
uint spi_get_dreq(spi_inst_t *spi, bool tx);
uint spi_get_baudrate(const spi_inst_t *spi);
bool spi_is_busy(const spi_inst_t *spi);
bool spi_is_readable(const spi_inst_t *spi);
int spi_write_blocking(spi_inst_t *spi, const uint8_t *data, size_t len);
