/**
 * ZuluSCSI™ - Copyright (c) 2022-2025 Rabbit Hole Computing™
 * Copyright (c) 2025-2026 Eric Helgeson <eric@bluescsi.com>
 *
 * ZuluSCSI™ firmware is licensed under the GPL version 3 or any later version.
 *
 * https://www.gnu.org/licenses/gpl-3.0.html
 * ----
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
**/

#include "BlueSCSI_platform.h"

#if PICO_CYW43_SUPPORTED
extern "C" {
#  include "pico/cyw43_arch.h"
}
#endif

#include "BlueSCSI_log.h"
#include <SdFat.h>
#include <sdio.h>
#include <scsi.h>
#include <tls.h>
#include <assert.h>
#include <hardware/gpio.h>
#include <hardware/pio.h>
#include <hardware/uart.h>
#include <hardware/pll.h>
#include <hardware/clocks.h>
#include <hardware/spi.h>
#include <hardware/adc.h>
#include <hardware/flash.h>
#include <hardware/structs/xip_ctrl.h>
#include <hardware/structs/usb.h>
#include <hardware/sync.h>
#include <hardware/vreg.h>
#include <hardware/watchdog.h>
#include <hardware/structs/scb.h>
#include <hardware/structs/watchdog.h>
#include <pico/bootrom.h>
#include "scsi_accel_target.h"
#include "custom_timings.h"
#include <BlueSCSI_settings.h>
#include <minIni.h>

#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
#include <hardware/i2c.h>
#define SDIO_PULLS false
#else
#define SDIO_PULLS true
#endif

#ifdef SD_USE_RP2350_SDIO
#include <sdio_rp2350.h>
#else
#include <sdio.h>
#endif

#include <tusb.h>
#include <class/cdc/cdc_device.h>

#include <pico/mutex.h>
#include <pico/time.h>
#ifndef BLUESCSI_BOOTLOADER_MAIN
#include <bsp/board_api.h>
#endif

mutex_t __usb_mutex;

// Background USB task — mirrors the Arduino-Pico core's approach of running
// tud_task() from a repeating timer alarm so that USB enumeration and CDC
// communication proceed even when the main loop hasn't started yet.
// Only needed on RP2040 — RP2350 USB works without it, and the ISR nesting
// pushes the 2KB stack over the limit during deep SD card call chains.
#if !defined(BLUESCSI_BOOTLOADER_MAIN) && defined(BLUESCSI_MCU_RP20XX)
static int __usb_task_irq;

static void __usb_irq()
{
    if (mutex_try_enter(&__usb_mutex, NULL))
    {
        tud_task();
        mutex_exit(&__usb_mutex);
    }
}

static int64_t __usb_timer_task(__unused alarm_id_t id, __unused void *user_data)
{
    irq_set_pending(__usb_task_irq);
    return 1000; // repeat every 1ms
}
#endif

#ifndef U8574_DEBUG
bool u8574_debug = false;
#else
bool u8574_debug = true;
#endif

#include <pico/multicore.h>

// Definitions of Global PIN definitions that may change depending on hardware rev
uint32_t SCSI_ACCEL_PINMASK = SCSI_ACCEL_SETPINS;
#if !(defined(BLUESCSI_ULTRA_WIDE) || defined(BLUESCSI_ULTRA))
uint8_t SCSI_OUT_REQ = SCSI_OUT_REQ_CURRENT;
uint8_t SCSI_OUT_SEL = SCSI_OUT_SEL_CURRENT;
uint8_t SPDIF_OUTPUT_PIN = GPIO_I2C_SCL;
#endif

#if defined(BLUESCSI_ULTRA_WIDE)
bool g_is_sca_model = false;
uint8_t sca_flag_bits = 0xFF;
#endif

#ifdef BLUESCSI_NETWORK
extern "C" {
#  include <pico/cyw43_arch.h>
}
#  ifdef BLUESCSI_RM2
#    include <pico/cyw43_driver.h>
#  endif
#endif // BLUESCSI_NETWORK

#ifdef PLATFORM_MASS_STORAGE
#include "BlueSCSI_platform_msc.h"
#endif

#ifdef ENABLE_AUDIO_OUTPUT_SPDIF
#  include "audio_spdif.h"
#elif defined(ENABLE_AUDIO_OUTPUT_I2S)
#  include "audio_i2s.h"
#endif // ENABLE_AUDIO_OUTPUT_SPDIF

extern bool g_rawdrive_active;

// Always define __isPicoW ourselves (no longer provided by Arduino-pico)
bool __isPicoW = false;

extern "C" {
#include "timings_RP2MCU.h"
const char *g_platform_name = PLATFORM_NAME;
static bool g_scsi_initiator = false;
static bool g_supports_initiator = false;
static uint32_t g_flash_chip_size = 0;
static bool g_uart_initialized = false;
static bool g_led_blinking = false;
static void usb_log_poll();

typedef void (*led_write_func_t)(bool state);
static void platform_write_led_gpio(bool state);
static void platform_write_led_picow(bool state);
#ifdef BLUESCSI_ULTRA_WIDE
static void platform_write_led_sca(bool state);
#endif
static void platform_write_led_noop(bool state) {}
static led_write_func_t g_led_write_func = platform_write_led_noop;

#if defined(PICO_CYW43_SUPPORTED)
static bool rm2_installed = false;
#endif

// Runtime detection wrapper - reads __isPicoW which is set by CheckPicoW()
bool platform_is_pico_w(void)
{
    return __isPicoW;
}

// The Pico, Pico W, Pico 2 and Pico 2 W modules regulate 3.3 V with an RT6150.
// Its PS pin selects PFM mode (the default, efficient at light load, more ripple)
// or PWM mode. The S/PDIF DAC board runs from that rail and its receiver PLL
// drops out on the PFM ripple whenever the SD card draws a burst (#438).
static bool g_smps_pwm_wanted = false;

bool platform_set_smps_pwm(bool on)
{
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE) || defined(BLUESCSI_RM2)
    (void)on;
    return false;
#else
    g_smps_pwm_wanted = on;
    if (platform_is_pico_w())
    {
#if PICO_CYW43_SUPPORTED
        // On a Pico W the pin belongs to the CYW43, so the chip must stay powered
        // and any code that reinitialises it has to call platform_smps_pwm_restore()
        cyw43_arch_gpio_put(CYW43_WL_GPIO_SMPS_PIN, on);
        return true;
#else
        return false;
#endif
    }
    // Pico and Pico 2 without wireless: the pin is GPIO 23, unused by the v2 pin map
    gpio_init(23);
    gpio_set_dir(23, GPIO_OUT);
    gpio_put(23, on);
    return true;
#endif
}

bool platform_smps_pwm_restore(void)
{
    return g_smps_pwm_wanted && platform_set_smps_pwm(true);
}

/***************/
/* GPIO init   */
/***************/

// Helper function to configure whole GPIO in one line
void gpio_conf(uint gpio, gpio_function_t fn, bool pullup, bool pulldown, bool output, bool initial_state, bool fast_slew)
{
    gpio_put(gpio, initial_state);
    gpio_set_dir(gpio, output);
    gpio_set_pulls(gpio, pullup, pulldown);
    gpio_set_function(gpio, fn);

    if (fast_slew)
    {
        pads_bank0_hw->io[gpio] |= PADS_BANK0_GPIO0_SLEWFAST_BITS;

#ifdef FAST_IO_DRIVE_STRENGTH
        gpio_set_drive_strength(gpio, FAST_IO_DRIVE_STRENGTH);
#endif
    }
}


#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
static void CheckPicoW() {
    /*
    TODO, make RM2 system work
    #define GPIO_RM2_ON   40
    #define GPIO_RM2_DATA 41
    #define GPIO_RM2_CS   42
    #define GPIO_RM2_CLK  44
    GPIO 43 is the indicator for whether an RM2 module is installed.
    The RM2 module will pull GPIO 43 high via a 4.7k resistor.
    Set this pin to write mode, write a low
    Wait a few microseconds
    Set this pin to read mode, get the value
    If true, RM2 installed
    If false, no RM2
    
    */
   // GPIO_RM2_DET


    //__isPicoW = false;
}
#else
/* The detection pin is the CYW43 clock line (GPIO29 / ADC3) on a W board and the
 * VSYS/3 divider on a non-W Pico. CYW43_PIN_WL_CLOCK only exists when the CYW43
 * driver is part of the build, so fall back to the same pin number by hand -
 * reading an ADC needs no driver. */
#ifdef CYW43_PIN_WL_CLOCK
#define PICOW_DETECT_PIN CYW43_PIN_WL_CLOCK
#else
#define PICOW_DETECT_PIN 29u
#endif

    /**
     * Runtime Pico W detection via ADC on CYW43 clock pin.
     * Works on both RP2040 and RP2350.
     * In PlatformIO, the Arduino framework handled this; in CMake builds we do it ourselves.
     */
static void CheckPicoW() {
    extern bool __isPicoW;
    /* Detection must run in EVERY build, not just BLUESCSI_NETWORK ones. Pico W
     * hardware is routinely flashed with non-network firmware, and a build that
     * wrongly assumes non-W then treats GPIO24 as VBUS in platform_sense_msc().
     * On a W that pin belongs to the CYW43, reads low, and USB mass storage mode
     * is refused - silently, because that check returns before the first dbgmsg.
     * The ADC probe below needs no CYW43 driver, so there is no reason to gate
     * it; it is the same probe the network builds have always used. */
    const uint detect_pin = PICOW_DETECT_PIN;
    adc_init();
    auto dir = gpio_get_dir(detect_pin);
    auto fnc = gpio_get_function(detect_pin);
    adc_gpio_init(detect_pin);
    adc_select_input(detect_pin - 26); // ADC0..3 are GPIO26..29
    auto adc_raw = adc_read();
    gpio_set_function(detect_pin, fnc);
    gpio_set_dir(detect_pin, dir);
    // dbgmsg concatenates its arguments, it is not printf - no format specifiers.
    dbgmsg("CheckPicoW adc", (int)detect_pin, ": ", (int)adc_raw);
    __isPicoW = (adc_raw < 200); // PicoW || Pico2W hold the line low
}
#endif


#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)

#define I2C_PORT i2c1
#define ULTRA_I2C_ADDR 0x20
#define SCA_I2C_ADDR 0x22           // For SCA production model

#define SCA_I2C_ADDR_PROTO 0x21     // For SCA prototype
#define SCA_CMD_INPUT 0x00          // Read operations only, reflects current input logic level of the pin
#define SCA_CMD_OUTPUT 0x01         // Bits sent here control the output data values
#define SCA_CMD_CONFIG 0x02         // Bits sent here, 1 indicate input, 0 is output
static bool is_sca_proto = false;

bool check_is_sca_model() {
    uint8_t response = 0;
    // Call for production model address
    int status = i2c_read_timeout_us(I2C_PORT, SCA_I2C_ADDR, &response, 1, false, 25000);
    if (status > 0) {
        return true;
    } else {
        // Check for the prototype address
        uint8_t cmd[1] = {SCA_CMD_INPUT};
        status = i2c_write_timeout_us(I2C_PORT, SCA_I2C_ADDR_PROTO, cmd, 1, true, 25000);
        if (status > 0) {
            status = i2c_read_timeout_us(I2C_PORT, SCA_I2C_ADDR_PROTO, &response, 1, false, 25000);
            // Only latch the prototype path once the chip actually responds,
            // so a failed probe doesn't leave later reads addressing it.
            if (status > 0) {
                is_sca_proto = true;
            }
        }
        return status > 0;
    }
}

uint8_t read_sca_flag_bits() {
    uint8_t sca_flags = 0;
    int status;
    if (is_sca_proto) {
        uint8_t cmd = SCA_CMD_INPUT;
        status = i2c_write_timeout_us(I2C_PORT, SCA_I2C_ADDR_PROTO, &cmd, 1, true, 25000);
        if (status > 0) {
            status = i2c_read_timeout_us(I2C_PORT, SCA_I2C_ADDR_PROTO, &sca_flags, 1, false, 25000);
            if (u8574_debug && status < 0) {
                logmsg("Failed to read SCA flag bits, phase 2: ", status);
            }
        } else {
            if (u8574_debug) {
                logmsg("Failed to read SCA flag bits, phase 1: ", status);
            }
        }
    } else {
        status = i2c_read_timeout_us(I2C_PORT, SCA_I2C_ADDR, &sca_flags, 1, false, 25000);
    }

    return sca_flags;
}

bool write_sca_bits(uint8_t flags) {
    int status;
    if (is_sca_proto) {
        uint8_t cmd[2] = {SCA_CMD_OUTPUT, flags};
        status = i2c_write_timeout_us(I2C_PORT, SCA_I2C_ADDR_PROTO, cmd, 2, true, 25000);
        if (status < 0 || status < 2) {
            return false;
        }
    } else {
        status = i2c_write_timeout_us(I2C_PORT, SCA_I2C_ADDR, &flags, 1, false, 25000);
    }
    return true;
}

void set_sca_led_on() {
    uint8_t flag_bits = read_sca_flag_bits();
    flag_bits = flag_bits & 0xEF;
    write_sca_bits(flag_bits);
}

void set_sca_led_off() {
    uint8_t flag_bits = read_sca_flag_bits();
    flag_bits = flag_bits | 0x10;
    write_sca_bits(flag_bits);
}

bool read_from_8574(uint8_t* state) {
    int status = i2c_read_timeout_us(I2C_PORT, ULTRA_I2C_ADDR, state, 1, false, 25000);
    if (u8574_debug) {
        logmsg("8574:R:,", *state, ":S:", status);
    }
    return status == 1;
}

bool is_debug_enabled() {
    uint8_t state;
    bool success = read_from_8574(&state);
    if (!success) {
        return false;
    }
    return (~state) & (1 << 3);
}

bool is_initiator_mode_enabled() {
    uint8_t state;
    bool success = read_from_8574(&state);
    if (!success) {
        return false;
    }
    return (~state) & (1 << 6);
}

bool is_initiator_USB_mode_enabled() {
    uint8_t state;
    bool success = read_from_8574(&state);
    if (!success) {
        return false;
    }
    return (~state) & (1 << 7);
}

/*
8 bit data value
Port Expander Bit [7:0]
Bit 0: SD Card Power On, high is ON and low is OFF
Bit 1: SD Card Power 3.3v / 1.8v switch, high is 3.3v and low is 1.8v
Bit 2: Low Level Enables Initiator Mode Output Signal
Bit 3: Input, Debug Mode
Bit 4: Expander A
Bit 5: Expander B
Bit 6, Input, Initiator Mode
Bit 7: Input, Inituator USB Mode
*/
// When calling this method, you must provide the exact data to write.
// Read from the 8574 first, change only the bits that need changing, and then call this method.
bool write_to_8574(uint8_t dataToWrite) {
    // 0, 1, 2 are definite outputs
    // 4, 5 are expander external
    // 3, 6, 7 are inputs
    uint8_t cmd = dataToWrite;
    if (u8574_debug) {
        logmsg("W:", cmd);
    }
    int result;
    // result = read_from_8574();
    // logmsg("CheckResult:", result);
    result = i2c_write_timeout_us(I2C_PORT, ULTRA_I2C_ADDR, &cmd, 1, false, 25000);
    if (result != 1) {
        return false;
    }
    return true;
}

bool platform_enable_initiator_signals() {
    uint8_t current_state = 0;
    bool success = read_from_8574(&current_state);
    if (success) {
        current_state = current_state & 0b11111011;
        success = write_to_8574(current_state);
    }
    return success;
}

bool platform_disable_initiator_signals() {
    uint8_t current_state = 0;
    bool success = read_from_8574(&current_state);
    if (success) {
        current_state = current_state | 0b00000100;
        success = write_to_8574(current_state);
    }
    return success;
}

bool platform_switch_SD_3_3v() {
    // Read current 8574 state
    bool operation_success;
    uint8_t u8574_state;
    uint8_t u8574_write;
    for (int i = 0; i < 4; i++) {
        // Retry loop, just in case
        operation_success = read_from_8574(&u8574_state);
        if (operation_success) {
            break;
        }
    }
    if (!operation_success) {
        //dbgmsg("8574 State Read Fail, Abort");
        return false;
    }
    // Change 1.8v bit to 1 (3.3v mode)
    u8574_write = (((uint8_t)u8574_state) | 0b10);

    // Write 8574
    if (write_to_8574(u8574_write)) {
        operation_success = read_from_8574(&u8574_state);
        if (u8574_state & 0b10) {
            return true;
        } else {
            return false;
        }
    } else {
        //dbgmsg("Write to 8574 failed");
        return false;
    }
}

bool platform_switch_SD_1_8v() {
    // Read current 8574 state
    bool operation_success;
    uint8_t u8574_state;
    uint8_t u8574_write;

    for (int i = 0; i < 4; i++) {
        // Retry loop, just in case
        operation_success = read_from_8574(&u8574_state);
        if (operation_success) {
            //logmsg("8574 State Read On Loop: ", i);
            break;
        }
    }
    if (u8574_state < 0) {
        //dbgmsg("8574 State Read Fail, Abort");
        return false;
    }
    // Change 1.8v bit to 0
    u8574_write = ((uint8_t)u8574_state) & 0b11111101;

    // Write 8574
    if (write_to_8574(u8574_write)) {
        operation_success = read_from_8574(&u8574_state);
        if ((~u8574_state) & 0b10) {
            return true;
        } else {
            return false;
        }
    } else {
        //dbgmsg("Write to 8574 failed");
        return false;
    }
}

bool platform_power_cycle_sd_card() {
    // Read current 8574 state
    bool operation_success;
    uint8_t u8574_state;
    uint8_t u8574_write;

    for (int i = 0; i < 4; i++) {
        // Retry loop, just in case
        operation_success = read_from_8574(&u8574_state);
        if (operation_success) {
            // logmsg("8574 State Read On Loop: ", i);
            break;
        }
    }

    if (u8574_state < 0) {
        //dbgmsg("8574 State Read Fail, Abort");
        return false;
    }

    // SDIO Pin Setup
    //        pin           function       pup    pdown  out   state  fast
    gpio_conf(SDIO_DAT_DIR, GPIO_FUNC_SIO, false, false, true, true,  true);
    gpio_conf(SDIO_CMD_DIR, GPIO_FUNC_SIO, false, false, true, true,  true);
    gpio_conf(SDIO_CLK,     GPIO_FUNC_SIO, true,  false, true, false, true);
    gpio_conf(SDIO_CMD,     GPIO_FUNC_SIO, true,  false, true, false, true);
    gpio_conf(SDIO_D0,      GPIO_FUNC_SIO, true,  false, true, false, true);
    gpio_conf(SDIO_D1,      GPIO_FUNC_SIO, true,  false, true, false, true);
    gpio_conf(SDIO_D2,      GPIO_FUNC_SIO, true,  false, true, false, true);
    gpio_conf(SDIO_D3,      GPIO_FUNC_SIO, true,  false, true, false, true);

    // Set 1.8v bit to 1 (meaning 3.3v mode), and set SD card power bit to 0 (off)
    u8574_write = ((((uint8_t)u8574_state) & 0b11111110) | 0b10);

    // Write 8574
    if (write_to_8574(u8574_write)) {
        operation_success = read_from_8574(&u8574_state);
    } else {
        //dbgmsg("Write to 8574 failed");
        return false;
    }

    // Wait just a moment to let the SD power rail droop to 0
    busy_wait_us_32(50000);

    // Turn power back on
    // Set 1.8v bit to 1, and set SD card power bit to 1 (on)
    u8574_write = ((uint8_t)u8574_state) | 0b11;

    // Write 8574
    operation_success = write_to_8574(u8574_write);

    // Wait just a moment to let the SD power rail recover
    busy_wait_us_32(30000);

    // Resume SDIO function on interface pins
    //        pin       function        pup    pdown  out   state  fast
    gpio_conf(SDIO_CLK, GPIO_FUNC_PIO1, true,  false, true, false, true);
    gpio_conf(SDIO_CMD, GPIO_FUNC_PIO1, true,  false, true, false, true);
    gpio_conf(SDIO_D0,  GPIO_FUNC_PIO1, true,  false, true, false, true);
    gpio_conf(SDIO_D1,  GPIO_FUNC_PIO1, true,  false, true, false, true);
    gpio_conf(SDIO_D2,  GPIO_FUNC_PIO1, true,  false, true, false, true);
    gpio_conf(SDIO_D3,  GPIO_FUNC_PIO1, true,  false, true, false, true);

    if (operation_success) {
        operation_success = read_from_8574(&u8574_state);
        return true;
    } else {
        //dbgmsg("Write to 8574 failed");
        return false;
    }

}

#endif  // BLUESCSI_ULTRA

static void reclock() {
    // ensure UART is fully drained before we mess up its clock
    if (uart_is_enabled(uart0))
        uart_tx_wait_blocking(uart0);

    // Set voltage regulator for high clock speeds (200+ MHz requires 1.15V)
    if (g_bluescsi_timings->clk_hz >= 200000000)
        vreg_set_voltage(VREG_VOLTAGE_1_15);

    // switch clk_sys and clk_peri to pll_usb
    // see code in 2.15.6.1 of the datasheet for useful comments
    clock_configure(clk_sys,
            CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLKSRC_CLK_SYS_AUX,
            CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB,
            48 * MHZ,
            48 * MHZ);
    clock_configure(clk_peri,
            0,
            CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB,
            48 * MHZ,
            48 * MHZ);
    // reset PLL
    pll_init(pll_sys,
        g_bluescsi_timings->pll.refdiv,
        g_bluescsi_timings->pll.vco_freq,
        g_bluescsi_timings->pll.post_div1,
        g_bluescsi_timings->pll.post_div2);

    // switch clocks back to pll_sys
    clock_configure(clk_sys,
            CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLKSRC_CLK_SYS_AUX,
            CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
            g_bluescsi_timings->clk_hz,
            g_bluescsi_timings->clk_hz);
    clock_configure(clk_peri,
            0,
            CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
            g_bluescsi_timings->clk_hz,
            g_bluescsi_timings->clk_hz);
    // reset UART for the new clock speed
    if (uart_is_enabled(uart0))
        uart_init(uart0, 1000000);
}

uint32_t platform_sys_clock_in_hz()
{
    return clock_get_hz(clk_sys);
}

bool platform_reclock(bluescsi_speed_grade_t speed_grade)
{
    CustomTimings ct;
    bool do_reclock = false;
    if (speed_grade != SPEED_GRADE_DEFAULT)
    {
        if (speed_grade == SPEED_GRADE_CUSTOM)
        {
            if (ct.use_custom_timings())
            {

                logmsg("Using custom timings found in \"", CUSTOM_TIMINGS_FILE, "\" for reclocking");
                do_reclock = ct.set_timings_from_file();
            }
            else
            {
                logmsg("Custom timings file, \"", CUSTOM_TIMINGS_FILE, "\" not found or disabled");
            }
        }
        else if (set_timings(speed_grade))
            do_reclock = true;

        if (do_reclock)
        {
#ifdef  ENABLE_AUDIO_OUTPUT
            if (g_bluescsi_timings->audio.audio_clocked)
                logmsg("Reclocking with these settings are compatible with CD audio playback");
            else
                logmsg("Reclocking with these settings may cause audio playback to be too fast or slow ");
#endif
            logmsg("Initial Clock set to ", (int) platform_sys_clock_in_hz() / MHZ, "MHz");
            logmsg("Reclocking the MCU to ",(int) g_bluescsi_timings->clk_hz / MHZ, "MHz");
#ifndef SD_USE_RP2350_SDIO
            logmsg("Setting the SDIO clock to ", (int)((g_bluescsi_timings->clk_hz / g_bluescsi_timings->sdio.clk_div_pio + (5 * MHZ / 10)) / MHZ) , "MHz");
#endif
            usb_log_poll();
            reclock();
            logmsg("After reclocking, system reports clock set to ", (int) platform_sys_clock_in_hz() / MHZ, "MHz");
        }
    }
    else
        dbgmsg("Speed grade is set to default, reclocking skipped");

    return do_reclock;
}

bool platform_rebooted_into_mass_storage()
{
    volatile uint32_t* scratch0 = (uint32_t *)(WATCHDOG_BASE + WATCHDOG_SCRATCH0_OFFSET);
    if (*scratch0 == REBOOT_INTO_MASS_STORAGE_MAGIC_NUM)
    {
        *scratch0 = 0;
        return true;
    }
    return false;
}

#ifdef HAS_DIP_SWITCHES
enum pin_setup_state_t  {SETUP_FALSE, SETUP_TRUE, SETUP_UNDETERMINED};
static pin_setup_state_t read_setup_ack_pin()
{
    /* Revision 2022d of the RP2040 hardware has problems reading initiator DIP switch setting.
     * The 74LVT245 hold current is keeping the GPIO_ACK state too strongly.
     * Detect this condition by toggling the pin up and down and seeing if it sticks.
     *
     * Revision 2023b and 2023c of the Pico boards have issues reading TERM and DEBUG DIP switch
     * settings. GPIO_ACK is externally pulled down to ground for later revisions.
     * If the state is detected as undetermined then the board is the 2023b or 2023c revision.
     */

    // Strong output high, then pulldown
    //        pin             function       pup   pdown   out    state  fast
    gpio_conf(SCSI_IN_ACK,  GPIO_FUNC_SIO, false, false, true,  true,  false);
    gpio_conf(SCSI_IN_ACK,  GPIO_FUNC_SIO, false, true,  false, true,  false);
    platform_delay_ms(1);
    bool ack_state1 = gpio_get(SCSI_IN_ACK);

    // Strong output low, then pullup
    //        pin             function       pup   pdown   out    state  fast
    gpio_conf(SCSI_IN_ACK,  GPIO_FUNC_SIO, false, false, true,  false, false);
    gpio_conf(SCSI_IN_ACK,  GPIO_FUNC_SIO, true,  false, false, false, false);
    platform_delay_ms(1);
    bool ack_state2 = gpio_get(SCSI_IN_ACK);

    if (ack_state1 == ack_state2)
    {
        // Ok, was able to read the state directly
        return !ack_state1 ? SETUP_TRUE : SETUP_FALSE;
    }

    // Enable OUT_BSY for a short time.
    // If in target mode, this will force GPIO_ACK high.
    gpio_put(SCSI_OUT_BSY, 0);
    delay_100ns();
    gpio_put(SCSI_OUT_BSY, 1);

    return SETUP_UNDETERMINED;
}
#endif

// Allows execution on Core1 via function pointers. Each function can take
// no parameters and should return nothing, operating via side-effects only.
mutex g_core1_mutex;
extern uint32_t __StackOneBottom;
#ifdef BLUESCSI_TLS
// TLS runs BearSSL on core 1 which needs much more stack than the 2KB default in SCRATCH_X
#define CORE1_TLS_STACK_SIZE 12288
static uint32_t g_core1_tls_stack[CORE1_TLS_STACK_SIZE / sizeof(uint32_t)] __attribute__((aligned(8)));
static uint32_t *const g_core1_stack_bottom = g_core1_tls_stack;
#else
static uint32_t *const g_core1_stack_bottom = &__StackOneBottom;
#endif
__attribute__((section(".time_critical.core1_handler")))
static void core1_handler() {
#ifdef BLUESCSI_MCU_RP23XX
    // Set stack overflow protection for core1
    // +32 bytes headroom for exception entry frame
    uint32_t core1_limit = (uint32_t)g_core1_stack_bottom + 32;
    asm volatile("msr MSPLIM, %0" : : "r"(core1_limit) : "memory");
#endif
    while (1) {
        void (*function)() = (void (*)()) multicore_fifo_pop_blocking();

        mutex_enter_blocking(&g_core1_mutex);
        (*function)();
        mutex_exit(&g_core1_mutex);
    }
}

#ifdef BLUESCSI_TLS
static void (*volatile g_core1_call_func)(void);
static volatile bool g_core1_call_done;

static void core1_call_wrapper()
{
    g_core1_call_func();
    __dmb();
    g_core1_call_done = true;
}

void platform_run_on_core1(void (*func)(void))
{
    g_core1_call_func = func;
    g_core1_call_done = false;
    __dmb();
    multicore_fifo_push_blocking((uintptr_t)&core1_call_wrapper);
    while (!g_core1_call_done)
    {
        tight_loop_contents();
    }
    __dmb();
}
#endif

static bool is2023a = false;
bool checkIs2023a() {
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    // BlueSCSI Ultra models don't have a "previous version" yet
    g_supports_initiator = true;
    return true;
#else

    gpio_conf(GPIO_I2C_SCL,   GPIO_FUNC_I2C, false, false, false,  false, true);
    gpio_conf(GPIO_I2C_SDA,   GPIO_FUNC_I2C, false, false, false,  false, true);
    is2023a = gpio_get(GPIO_I2C_SCL) && gpio_get(GPIO_I2C_SDA);
    if (is2023a) {
        g_supports_initiator = true;
#if defined(ENABLE_AUDIO_OUTPUT_SPDIF)
        logmsg("SPDIF Mode Enabled - I2C Disabled");
#else
        logmsg("I2C Supported");
        gpio_conf(GPIO_I2C_SCL,   GPIO_FUNC_I2C, true, false, false,  true, true);
        gpio_conf(GPIO_I2C_SDA,   GPIO_FUNC_I2C, true, false, false,  true, true);
        // Use Pico SDK methods
        gpio_set_function(GPIO_I2C_SCL, GPIO_FUNC_I2C);
        gpio_set_function(GPIO_I2C_SDA, GPIO_FUNC_I2C);
        // gpio_pull_up(GPIO_I2C_SCL);  // TODO necessary?
        // gpio_pull_up(GPIO_I2C_SDA);
#endif
    } else {
        dbgmsg("I2C not supported on this rev of hardware");
        /* Check option switch settings */
        // Option switches: S1 is iATN, S2 is iACK
        // gpio_conf(BUTTON_SW1_PRE202309a,    GPIO_FUNC_SIO, true, false, false, false, false);
        // gpio_conf(BUTTON_SW1_PRE202309a,    GPIO_FUNC_SIO, false, false, false, false, false);
        // platform_delay_ms(10); /// Settle time
        gpio_conf(BUTTON_SW1_PRE202309a,    GPIO_FUNC_SIO, true, false, false, false, false);
        gpio_conf(BUTTON_SW2_PRE202309a,    GPIO_FUNC_SIO, true, false, false, false, false);

        // Reset REQ to the appropriate pin for older hardware
        SCSI_OUT_REQ = SCSI_OUT_REQ_PRE09A;
        SCSI_ACCEL_PINMASK = SCSI_ACCEL_SETPINS_PRE09A;
        SCSI_OUT_SEL = SCSI_OUT_SEL_PRE09A;

#if defined(ENABLE_AUDIO_OUTPUT_SPDIF)
        SPDIF_OUTPUT_PIN = SWO_PIN;
        gpio_conf(SWO_PIN, GPIO_FUNC_SIO, false, false, true,true, true);
#else
        // Initialize logging to SWO pin (UART0)
        gpio_conf(SWO_PIN,        GPIO_FUNC_UART,false,false, true,  false, true);
        uart_init(uart0, 115200);
        g_uart_initialized = true;
#endif
    }

    gpio_conf(SCSI_OUT_SEL,   GPIO_FUNC_SIO, true, false, true,  true, true);

    return is2023a;
#endif
}

void platform_setup_sd() {
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    i2c_init(i2c1, 100000);
#else
    // SD card pins
    // Card is used in SDIO mode for main program, and in SPI mode for crash handler & bootloader.
    //        pin             function       pup   pdown  out    state fast
    gpio_conf(SD_SPI_SCK,     GPIO_FUNC_SPI, true, false, true,  true, true);
    gpio_conf(SD_SPI_MOSI,    GPIO_FUNC_SPI, true, false, true,  true, true);
    gpio_conf(SD_SPI_MISO,    GPIO_FUNC_SPI, true, false, false, true, true);
    gpio_conf(SD_SPI_CS,      GPIO_FUNC_SIO, true, false, true,  true, true);
    gpio_conf(SDIO_D1,        GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SDIO_D2,        GPIO_FUNC_SIO, true, false, false, true, true);
#endif
}

#ifdef BLUESCSI_MCU_RP23XX
static void __no_inline_not_in_flash_func(set_flash_clock)()
{
    // Ensure that high performance 4-bit flash mode is used for code fetches.
    // This is normally the default but if coming through rom_chain_image() the
    // flash may be in 1-bit mode after flash_do_cmd() call.
    // See https://github.com/raspberrypi/pico-bootrom-rp2350/issues/10
    //
    // Flash clock divider 3 gives 50 MHz clock for 150 MHz, and 83 for 250 MHz.
    // The W25Q16JV maximum is 133 MHz.
    //
    // In practice most of the code is in cache or RAM, so the performance effect
    // of higher clocks is not huge.
    rom_flash_exit_xip();
    rom_flash_select_xip_read_mode(BOOTROM_XIP_MODE_EBH_QUAD, 3);
}
#endif

extern uint32_t __StackBottom;

void platform_init()
{
#ifdef BLUESCSI_MCU_RP23XX
    // Set stack overflow protection for core0
    // +32 bytes headroom for exception entry frame
    uint32_t core0_limit = (uint32_t)&__StackBottom + 32;
    asm volatile("msr MSPLIM, %0" : : "r"(core0_limit) : "memory");
#endif

    mutex_init(&__usb_mutex);
#ifndef BLUESCSI_BOOTLOADER_MAIN
    board_init();
    tusb_init();

#ifdef BLUESCSI_MCU_RP20XX
    // Start background USB task timer so enumeration proceeds during setup.
    // Only needed on RP2040 — see comment at __usb_timer_task definition.
    __usb_task_irq = user_irq_claim_unused(true);
    irq_set_exclusive_handler(__usb_task_irq, __usb_irq);
    // Run tud_task() at the lowest IRQ priority so the SCSI-critical IRQs
    // (DMA_IRQ_0 buffer-swap, selection-detect GPIO) — which sit at the
    // default priority - always preempt an in-progress tud_task(). tud_task()
    irq_set_priority(__usb_task_irq, PICO_LOWEST_IRQ_PRIORITY);
    irq_set_enabled(__usb_task_irq, true);
    add_alarm_in_us(1000, __usb_timer_task, NULL, true);
#endif
#endif

    CheckPicoW();

#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    i2c_init(i2c1, 100000);
#endif
    // Make sure second core is stopped
    multicore_reset_core1();

    // Keep negotiated sync limits aligned with the currently selected timing set
    // even when no explicit reclocking profile is applied.
    update_sync_period_limits();

    pio_clear_instruction_memory(pio0);
    pio_clear_instruction_memory(pio1);

    /* First configure the pins that affect external buffer directions.
     * RP2040 defaults to pulldowns, while these pins have external pull-ups.
     */
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    gpio_conf(SCSI_DATA_DIR,  GPIO_FUNC_SIO, false,false, true,  false, true);
    gpio_conf(SCSI_OUT_RST,   GPIO_FUNC_SIO, false,false, false,  true, true);
    gpio_conf(SCSI_OUT_BSY,   GPIO_FUNC_SIO, false,false, true,  true, true);
#ifdef SDIO_DEBUG
    // Set up debug pins (I2S on production hardware)
    //        pin        function       pup    pdown  out    state fast
    gpio_conf(GPIO_I2S_BCLK,   GPIO_FUNC_SIO, false, false, true,  false, true);
    gpio_conf(GPIO_I2S_WS,    GPIO_FUNC_SIO, false, false, true,  false, true);
    gpio_conf(GPIO_I2S_DOUT,  GPIO_FUNC_SIO, false, false, true,  false, true);
#endif
#else
    //        pin             function       pup   pdown  out    state fast
    gpio_conf(SCSI_DATA_DIR,  GPIO_FUNC_SIO, false,false, true,  true, true);
    gpio_conf(SCSI_OUT_RST,   GPIO_FUNC_SIO, false,false, true,  true, true);
    gpio_conf(SCSI_OUT_BSY,   GPIO_FUNC_SIO, false,false, true,  true, true);
#endif
    platform_delay_ms(10);

#ifndef DISABLE_SWO
    /* Initialize logging to SWO pin (UART0) */
    // gpio_conf(SWO_PIN,        GPIO_FUNC_UART,false,false, true,  false, true);
    // uart_init(uart0, 1000000);
    // g_uart_initialized = true;
#endif // DISABLE_SWO
    logmsg("Platform: ", g_platform_name, " (", PLATFORM_PID, platform_is_pico_w() ? "/W" : "", ")");
    logmsg("FW Version: ", g_log_firmwareversion);

#if (PICO_CYW43_SUPPORTED && !defined(BLUESCSI_RM2) && !defined(BLUESCSI_BOOTLOADER_MAIN))
    // Initialize CYW43 for Pico W boards (LED control, VBUS detection).
    // RM2 boards configure custom CYW43 pins in platform_late_init() instead.
    // Network code reinitializes CYW43 later in platform_network_init().
    if (platform_is_pico_w() && cyw43_arch_init()) {
        logmsg("CYW43 driver init failed");
    }
#endif

// debug log general flag
    g_log_debug = false;
    //logmsg ("SCSI termination is handled by a hardware jumper");

        // logmsg("===========================================================");
        // logmsg(" Powered by Raspberry Pi");
        // logmsg("            Raspberry Pi is a trademark of Raspberry Pi Ltd");
        // logmsg("===========================================================");

    // Get flash chip size
    uint8_t cmd_read_jedec_id[4] = {0x9f, 0, 0, 0};
    uint8_t response_jedec[4] = {0};
    uint32_t saved_irq = save_and_disable_interrupts();
    flash_do_cmd(cmd_read_jedec_id, response_jedec, 4);
    restore_interrupts(saved_irq);
    g_flash_chip_size = (1 << response_jedec[3]);
    logmsg("Flash chip size: ", (int)(g_flash_chip_size / 1024), " kB");
    platform_setup_sd();

#ifdef BLUESCSI_MCU_RP23XX
    set_flash_clock();
#endif

    // LED pin
    if (!platform_is_pico_w()) {
        gpio_conf(LED_PIN,    GPIO_FUNC_SIO, false, false, true, false, false);
    }


#if (defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)) && defined(GPIO_I2C_SDA)
    // I2C pins
    //        pin             function       pup   pdown  out    state fast
    gpio_conf(GPIO_I2C_SCL,   GPIO_FUNC_I2C, true,false, false,  true, true);
    gpio_conf(GPIO_I2C_SDA,   GPIO_FUNC_I2C, true,false, false,  true, true);
#endif  // GPIO_I2C_SDA

#if defined(BLUESCSI_ULTRA_WIDE)
    // Check whether this is the SCA model
    if (check_is_sca_model()) {
        sca_flag_bits = read_sca_flag_bits();
        g_is_sca_model = true;
        logmsg("SCA Model Detected, Assigned SCSI ID: ", (int)~((sca_flag_bits & 0xF) | 0xFFFFFFF0));
    }
#endif

#ifdef GPIO_USB_POWER
    gpio_conf(GPIO_USB_POWER, GPIO_FUNC_SIO, false, false, false,  false, false);
#endif

#ifdef GPIO_EJECT_BTN
    gpio_conf(GPIO_EJECT_BTN, GPIO_FUNC_SIO, false,false, false,  false, false);
#endif

    checkIs2023a();
}

void platform_enable_initiator_mode()
{
    g_scsi_initiator = true;
    platform_initiator_gpio_setup();
}

// late_init() only runs in main application, SCSI not needed in bootloader
void platform_late_init()
{
#if PICO_CYW43_SUPPORTED
    if (platform_is_pico_w()) {
        g_led_write_func = platform_write_led_picow;
    } else
#endif
    {
        g_led_write_func = platform_write_led_gpio;
    }

#if defined(HAS_DIP_SWITCHES) && defined(PLATFORM_HAS_INITIATOR_MODE)
    if (g_scsi_initiator == true)
    {
        logmsg("*************************************************************************");
        logmsg("     SCSI initiator mode enabled, expecting SCSI disks on the bus        ");
        logmsg("*************************************************************************");
    }
    else
    {
        logmsg("SCSI target/disk mode selected by DIP switch, acting as a SCSI disk");
    }
#else
    // Initiator mode detected will be detected via ini.
#endif // defined(HAS_DIP_SWITCHES) && defined(PLATFORM_HAS_INITIATOR_MODE)

    /* Initialize SCSI pins to required modes.
     * SCSI pins should be inactive / input at this point.
     */

    // SCSI data bus direction is switched by DATA_DIR signal.
    // Pullups make sure that no glitches occur when switching direction.
    //        pin             function       pup   pdown  out    state fast
    gpio_conf(SCSI_IO_DB0,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB1,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB2,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB3,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB4,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB5,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB6,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB7,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DBP,    GPIO_FUNC_SIO, true, false, false, true, true);

#ifdef SCSI_IO_DB8
    gpio_conf(SCSI_IO_DB8,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB9,    GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB10,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB11,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB12,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB13,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB14,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DB15,   GPIO_FUNC_SIO, true, false, false, true, true);
    gpio_conf(SCSI_IO_DBP1,   GPIO_FUNC_SIO, true, false, false, true, true);
#endif

    dbgmsg("Starting Core1 dispatcher");
    mutex_init(&g_core1_mutex);
#ifdef BLUESCSI_TLS
    multicore_launch_core1_with_stack(core1_handler, g_core1_tls_stack, sizeof(g_core1_tls_stack));
#else
    multicore_launch_core1(core1_handler);
#endif

    if (!g_scsi_initiator)
    {
        // Act as SCSI device / target

        // SCSI control outputs
        //        pin             function       pup   pdown  out    state fast
        gpio_conf(SCSI_OUT_IO,    GPIO_FUNC_SIO, false,false, true,  true, true);
        gpio_conf(SCSI_OUT_MSG,   GPIO_FUNC_SIO, false,false, false,  true, true);

        // REQ pin is switched between PIO and SIO, pull-up makes sure no glitches
        gpio_conf(SCSI_OUT_REQ,   GPIO_FUNC_SIO, true ,false, true,  true, true);

        // Shared pins are changed to input / output depending on communication phase
        gpio_conf(SCSI_IN_SEL,    GPIO_FUNC_SIO, false, false, false, true, true);
        if (SCSI_OUT_CD != SCSI_IN_SEL)
        {
            gpio_conf(SCSI_OUT_CD,    GPIO_FUNC_SIO, false,false, true,  true, true);
        }

        gpio_conf(SCSI_IN_BSY,    GPIO_FUNC_SIO, false, false, false, true, true);
        if (SCSI_OUT_MSG != SCSI_IN_BSY)
        {
            gpio_conf(SCSI_OUT_MSG,    GPIO_FUNC_SIO, false, false, true,  true, true);
        }

        // SCSI control inputs
        //        pin             function       pup   pdown  out    state fast
        gpio_conf(SCSI_IN_ACK,    GPIO_FUNC_SIO, true, false, false, true, false);
        gpio_conf(SCSI_IN_ATN,    GPIO_FUNC_SIO, true, false, false, true, false);
        gpio_conf(SCSI_IN_RST,    GPIO_FUNC_SIO, true, false, false, true, false);

        // Turn off SEL output
        gpio_conf(SCSI_OUT_SEL, GPIO_FUNC_SIO, true, false, false, true, false);

#if defined(BLUESCSI_ULTRA_WIDE) || defined (BLUESCSI_ULTRA)
    logmsg("Clocking to standard I2S-compatible base speed");
    platform_reclock(SPEED_GRADE_BASE_155MHZ);
#elif defined(BLUESCSI_MCU_RP23XX)
    logmsg("Reclock Pico 2/2W based boards to standardized speed");
#if defined(ENABLE_AUDIO_OUTPUT_SPDIF)
    platform_reclock(SPEED_GRADE_AUDIO_SPDIF);
#else
    platform_reclock(SPEED_GRADE_BASE_155MHZ);
#endif
#elif defined(BLUESCSI_MCU_RP20XX)
    logmsg("Reclock RP2040 & Pico 1/1W based boards to standardized speed");
#if defined(ENABLE_AUDIO_OUTPUT_SPDIF)
    platform_reclock(SPEED_GRADE_AUDIO_SPDIF);
#else
    platform_reclock(SPEED_GRADE_BASE_203MHZ);
#endif
#endif

#ifdef ENABLE_AUDIO_OUTPUT_I2S
    logmsg("BlueSCSI CD Audio enabled - requires DAC");
    audio_setup();
#endif

#ifdef BLUESCSI_RM2
    // Configure RM2 WiFi module pins BEFORE initializing CYW43 driver
    uint rm2_pins[CYW43_PIN_INDEX_WL_COUNT] = {0};
    rm2_pins[CYW43_PIN_INDEX_WL_REG_ON] = GPIO_RM2_ON;
    rm2_pins[CYW43_PIN_INDEX_WL_DATA_OUT] = GPIO_RM2_DATA;
    rm2_pins[CYW43_PIN_INDEX_WL_DATA_IN] = GPIO_RM2_DATA;
    rm2_pins[CYW43_PIN_INDEX_WL_HOST_WAKE] = GPIO_RM2_DATA;
    rm2_pins[CYW43_PIN_INDEX_WL_CLOCK] = GPIO_RM2_CLK;
    rm2_pins[CYW43_PIN_INDEX_WL_CS] = GPIO_RM2_CS;
    assert(PICO_OK == cyw43_set_pins_wl(rm2_pins));

    if (cyw43_arch_init()) {
        logmsg("CYW43/RM2 driver init failed");
    }

    // TODO: Do we need this reclock before checking for RM2?
    if (platform_reclock(SPEED_GRADE_BASE_155MHZ))
    {
        // The iface check turns on the LED on the RM2 early in the init process
        // Should tell the user that the RM2 is working
        if(platform_network_iface_check())
        {
            logmsg("RM2 found");
        }
        else
        {
# ifdef BLUESCSI_ULTRA
            logmsg("RM2 not found, upclocking");
            platform_reclock(SPEED_GRADE_AUDIO_I2S);
# else
            logmsg("RM2 not found");
# endif
        }
    }
    else
    {
        logmsg("RM2 not found");
    }
#endif

// This should turn on the LED for Pico 1/2 W devices early in the init process
// It should help indicate to the user that interface is working and the board is ready for DaynaPORT
#if  defined(BLUESCSI_NETWORK) && ! defined(BLUESCSI_RM2)
    if (platform_network_supported()) {
        platform_network_iface_check();
    }
#endif

    }
    else
    {
#ifndef PLATFORM_HAS_INITIATOR_MODE
        assert(false);
#else
        platform_initiator_gpio_setup();
#endif  // PLATFORM_HAS_INITIATOR_MODE
    }

    scsi_accel_rp2040_init();
}

// Act as SCSI initiator
void platform_initiator_gpio_setup() {
    //        pin             function       pup    pdown  out    state fast
    gpio_conf(SCSI_IN_IO,     GPIO_FUNC_SIO, false, false, false, true, false);
    gpio_conf(SCSI_IN_MSG,    GPIO_FUNC_SIO, false, false, false, true, false);
    gpio_conf(SCSI_IN_CD,     GPIO_FUNC_SIO, false, false, false, true, false);
    gpio_conf(SCSI_IN_REQ,    GPIO_FUNC_SIO, false, false, false, true, false);
    gpio_conf(SCSI_IN_BSY,    GPIO_FUNC_SIO, false, false, false, true, false);
    gpio_conf(SCSI_IN_RST,    GPIO_FUNC_SIO, true,  false, false, true, false);
    gpio_conf(SCSI_OUT_SEL,   GPIO_FUNC_SIO, false, false, true,  true, true);
    gpio_conf(SCSI_OUT_ACK,   GPIO_FUNC_SIO, true,  false, true,  true, true);
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    gpio_conf(SCSI_OUT_ATN,   GPIO_FUNC_SIO, false,false, true,  true, true);  // ATN output is unused on standard BlueSCSI
#endif
}

bool platform_supports_initiator_mode() {
    return g_supports_initiator;
}

void platform_post_sd_card_init()
{
#if defined(ENABLE_AUDIO_OUTPUT)
        // one-time control setup for DMA channels and second core
        audio_setup();
#endif // ENABLE_AUDIO_OUTPUT
}

bool platform_is_initiator_mode_enabled()
{
    return g_scsi_initiator;
}

void platform_write_led(bool state)
{
    if (g_led_blinking) return;

    if (g_scsi_settings.getSystem()->invertStatusLed)
        state = !state;
    g_led_write_func(state);
}

void platform_set_blink_status(bool status)
{
    g_led_blinking = status;
}

void platform_write_led_override(bool state)
{
    if (g_scsi_settings.getSystem()->invertStatusLed)
        state = !state;
    g_led_write_func(state);

}

static void platform_write_led_picow(bool state)
{
#if PICO_CYW43_SUPPORTED && !defined(BLUESCSI_BOOTLOADER_MAIN)
    // CYW43_WL_GPIO_LED_PIN: 0 but we dont want to pull in the cyw43 driver/header/etc
    cyw43_arch_gpio_put(0, state);
#endif
}

static void platform_write_led_gpio(bool state)
{
    gpio_put(LED_PIN, state);
}

#ifdef BLUESCSI_ULTRA_WIDE
void platform_write_led_sca(bool state)
{
    if (state) {
        set_sca_led_on();
    } else {
        set_sca_led_off();
    }
}
#endif

void platform_disable_led(void)
{
    if (!platform_is_pico_w()) {
        //        pin      function       pup   pdown  out    state fast
        gpio_conf(LED_PIN, GPIO_FUNC_SIO, false,false, false, false, false);
    }
    g_led_write_func = platform_write_led_noop;
    logmsg("Disabling status LED");
}

#ifdef BLUESCSI_TLS
void platform_tls_init(void)
{
    tlsLoadTrustAnchors();
    scsiTLSInit();
}
#endif

#ifdef BLUESCSI_ULTRA_WIDE
void platform_use_sca_led(void)
{
    g_led_write_func = platform_write_led_sca;
}
#endif

uint8_t platform_no_sd_card_on_init_error_code()
{
    return SDIO_ERR_RESPONSE_TIMEOUT;
}

/*****************************************/
/* Crash handlers                        */
/*****************************************/

extern SdFs SD;
extern uint32_t __StackTop;

void platform_emergency_log_save()
{
    if (g_rawdrive_active)
        return;
    platform_set_sd_callback(NULL, NULL);
    SD.begin(SD_CONFIG_CRASH);
    FsFile crashfile = SD.open(CRASHFILE, O_WRONLY | O_CREAT | O_TRUNC);

    if (!crashfile.isOpen())
    {
        // Try to reinitialize
        int max_retry = 10;
        while (max_retry-- > 0 && !SD.begin(SD_CONFIG_CRASH));

        crashfile = SD.open(CRASHFILE, O_WRONLY | O_CREAT | O_TRUNC);
    }

    uint32_t startpos = 0;
    crashfile.write(log_get_buffer(&startpos));
    crashfile.write(log_get_buffer(&startpos));
    crashfile.flush();
    crashfile.close();
}


static void usb_log_poll();
static void usb_input_poll();

__attribute__((noinline))
void show_hardfault(uint32_t *sp)
{
    uint32_t pc = sp[6];
    uint32_t lr = sp[5];

    logmsg("--------------");
    logmsg("CRASH!");
    logmsg("Platform: ", g_platform_name);
    logmsg("FW Version: ", g_log_firmwareversion);
    logmsg("scsiDev.cdb: ", bytearray(scsiDev.cdb, 12));
    logmsg("scsiDev.phase: ", (int)scsiDev.phase);
    logmsg("SP: ", (uint32_t)sp);
    logmsg("PC: ", pc);
    logmsg("LR: ", lr);
    logmsg("R0: ", sp[0]);
    logmsg("R1: ", sp[1]);
    logmsg("R2: ", sp[2]);
    logmsg("R3: ", sp[3]);

#ifdef BLUESCSI_MCU_RP23XX
    // Log fault status registers for better crash diagnostics on Cortex-M33
    volatile uint32_t *cfsr = (volatile uint32_t *)0xE000ED28;
    volatile uint32_t *hfsr = (volatile uint32_t *)0xE000ED2C;
    volatile uint32_t *mmfar = (volatile uint32_t *)0xE000ED34;
    volatile uint32_t *bfar = (volatile uint32_t *)0xE000ED38;
    logmsg("CFSR: ", *cfsr);
    logmsg("HFSR: ", *hfsr);
    if (*cfsr & 0x00000080) logmsg("MMFAR: ", *mmfar); // MMARVALID
    if (*cfsr & 0x00008000) logmsg("BFAR: ", *bfar);   // BFARVALID
    if (*cfsr & 0x00100000) logmsg("=> Stack overflow detected (STKOF)");
    if (*cfsr & 0x00020000) logmsg("=> Invalid state (INVSTATE)");
    if (*cfsr & 0x00010000) logmsg("=> Undefined instruction (UNDEFINSTR)");
    if (*cfsr & 0x00000400) logmsg("=> Imprecise bus fault (IMPRECISERR)");
    if (*cfsr & 0x00000200) logmsg("=> Precise bus fault (PRECISERR)");
    if (*cfsr & 0x00000002) logmsg("=> Data access violation (DACCVIOL)");
    if (*cfsr & 0x00000001) logmsg("=> Instruction access violation (IACCVIOL)");
#endif

    uint32_t *p = (uint32_t*)((uint32_t)sp & ~3);

    for (int i = 0; i < 8; i++)
    {
        if (p == &__StackTop) break; // End of stack

        logmsg("STACK ", (uint32_t)p, ":    ", p[0], " ", p[1], " ", p[2], " ", p[3]);
        p += 4;
    }

    platform_emergency_log_save();

    while (1)
    {
        usb_log_poll();
        // Flash the crash address on the LED
        // Short pulse means 0, long pulse means 1
        int base_delay = 500;
        for (int i = 31; i >= 0; i--)
        {
            LED_OFF();
            for (int j = 0; j < base_delay; j++) busy_wait_ms(1);

            int delay = (pc & (1 << i)) ? (3 * base_delay) : base_delay;
            LED_ON();
            for (int j = 0; j < delay; j++) busy_wait_ms(1);
            LED_OFF();
        }

        for (int j = 0; j < base_delay * 10; j++) busy_wait_ms(1);
    }
}

__attribute__((naked, interrupt))
void isr_hardfault(void)
{
#ifdef BLUESCSI_MCU_RP23XX
    // Save current MSP for diagnostics, then reset stack so crash handler
    // can run even after a stack overflow.
    asm("mrs r0, msp\n"
        "ldr r1, =__StackTop\n"
        "msr msp, r1\n"
        "bl show_hardfault": : : "r0", "r1");
#else
    // Copies stack pointer into first argument
    asm("mrs r0, msp\n"
        "bl show_hardfault": : : "r0");
#endif
}


/*****************************************/
/* Debug logging and watchdog            */
/*****************************************/

static bool usb_serial_connected()
{
    static bool connected;
    static uint32_t last_check_time;

#ifdef PLATFORM_MASS_STORAGE
    if (platform_msc_lock_get()) return connected; // Avoid re-entrant USB events
#endif

    if (last_check_time == 0 || (uint32_t)(platform_millis() - last_check_time) > 50)
    {
        connected = tud_cdc_connected();
        last_check_time = platform_millis();
    }

    return connected;
}

// Send log data to USB UART if USB is connected.
// Data is retrieved from the shared log ring buffer and
// this function sends as much as fits in USB CDC buffer.
//
// This is normally called by platform_reset_watchdog() in
// the normal polling loop. If code hangs, the watchdog_callback()
// also starts calling this after 2 seconds.
// This ensures that log messages get passed even if code hangs,
// but does not unnecessarily delay normal execution.
static void usb_log_poll()
{
    static uint32_t logpos = 0;

    if (!usb_serial_connected()) return;

#ifdef PLATFORM_MASS_STORAGE
    if (platform_msc_lock_get()) return; // Avoid re-entrant USB events
#endif

    if (tud_cdc_write_available() > 0)
    {
        // Retrieve pointer to log start and determine number of bytes available.
        uint32_t available = 0;
        const char *data = log_get_buffer(&logpos, &available);
                // Limit to CDC packet size
        uint32_t len = available;
        if (len == 0) return;
        if (len > CFG_TUD_CDC_EP_BUFSIZE) len = CFG_TUD_CDC_EP_BUFSIZE;

        // Update log position by the actual number of bytes sent
        // If USB CDC buffer is full, this may be 0
        uint32_t actual = tud_cdc_write(data, len);
        tud_cdc_write_flush();
        logpos -= available - actual;
    }
}

// Grab input from USB Serial terminal
static void usb_input_poll()
{
    if (!usb_serial_connected()) return;

#ifdef PLATFORM_MASS_STORAGE
    if (platform_msc_lock_get()) return; // Avoid re-entrant USB events
#endif

    // Capture reboot key sequence
    static bool mass_storage_reboot_keyed = false;
    static bool basic_reboot_keyed = false;
    static bool uf2_reboot_keyed = false;
    volatile uint32_t* scratch0 = (uint32_t *)(WATCHDOG_BASE + WATCHDOG_SCRATCH0_OFFSET);
    uint32_t available = tud_cdc_available();
    if(available > 0)
    {
        int32_t read = tud_cdc_read_char();
        switch((char) read)
        {
            case 'R':
            case 'r':
                basic_reboot_keyed = true;
                mass_storage_reboot_keyed = uf2_reboot_keyed = false;
                logmsg("Basic reboot requested, press 'y' to engage or any key to clear");
                break;
            case 'M':
            case 'm':
                mass_storage_reboot_keyed = true;
                basic_reboot_keyed = uf2_reboot_keyed = false;
                logmsg("Boot into mass storage requested, press 'y' to engage or any key to clear");
                break;
            case 'B':
            case 'b':
                uf2_reboot_keyed = true;
                basic_reboot_keyed = mass_storage_reboot_keyed = false;
                logmsg("Boot into uf2 bootloader requested, press 'y' to engage or any key to clear");
                break;
            case 'd':
            case 'D':
                g_log_debug = !g_log_debug;
                logmsg("Debug logging ", g_log_debug ? "enabled" : "disabled");
                break;
            case 'H':
            case 'h':
                logmsg("Available commands:");
                logmsg("  r - Reboot");
                logmsg("  m - Reboot into mass storage mode");
                logmsg("  b - Reboot into uf2 bootloader");
                logmsg("  d - Toggle debug logging");
                logmsg("  h - Show this help message");
                break;
            case 'Y':
            case 'y':
                if (mass_storage_reboot_keyed)
                {
                    logmsg("Rebooting into mass storage");
                    // A watchdog reset drops the supply on some boards (Ultra Wide
                    // reports HAD_POR afterwards), wiping the scratch0 magic.
                    // SYSRESETREQ keeps the watchdog block powered so it survives.
                    // Arm only once confirmed. Setting it on 'm' outlived
                    // "Cleared reboot setting" and any later reset booted into
                    // mass storage.
                    *scratch0 = REBOOT_INTO_MASS_STORAGE_MAGIC_NUM;
                    // platform_delay_ms_with_usb() only runs tud_task(); usb_log_poll()
                    // is what moves the log into the CDC FIFO, so pump both or the
                    // message above never reaches the console before the reset.
                    for (int i = 0; i < 20; i++)
                    {
                        usb_log_poll();
                        platform_delay_ms_with_usb(10);
                    }
                    scb_hw->aircr = 0x05FA0004;
                    while (1);
                }
                else if (basic_reboot_keyed)
                {
                    logmsg("Rebooting");
                    watchdog_reboot(0, 0, 2000);
                } else if (uf2_reboot_keyed) {
                    rom_reset_usb_boot(0, 0);
                }
                break;
            case '\n':
                break;

            default:
                if (basic_reboot_keyed || mass_storage_reboot_keyed || uf2_reboot_keyed)
                    logmsg("Cleared reboot setting");
                mass_storage_reboot_keyed =basic_reboot_keyed = uf2_reboot_keyed = false;
        }
    }
}
// Use ADC to implement supply voltage monitoring for the +3.0V rail.
// This works by sampling the temperature sensor channel, which has
// a voltage of 0.7 V, allowing to calculate the VDD voltage.
static void adc_poll()
{
#if PLATFORM_VDD_WARNING_LIMIT_mV > 0
    static bool initialized = false;
    static bool adc_initial_logged = false;
    static int lowest_vdd_seen = PLATFORM_VDD_WARNING_LIMIT_mV;
    static uint32_t pending_warn_time = 0;
    static int pending_warn_mV = 0;

    if (!initialized)
    {
        adc_init();
        adc_set_temp_sensor_enabled(true);
        adc_set_clkdiv(65535); // Lowest samplerate, about 2 kHz
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
        adc_select_input(8);
#else
        adc_select_input(4);
#endif
        adc_fifo_setup(true, false, 0, false, false);
        adc_run(true);
        initialized = true;
    }

#ifdef ENABLE_AUDIO_OUTPUT_SPDIF
    /*
    * If ADC sample reads are done, either via direct reading, FIFO, or DMA,
    * at the same time a SPI DMA write begins, it appears that the first
    * 16-bit word of the DMA data is lost. This causes the bitstream to glitch
    * and audio to 'pop' noticably. For now, just disable ADC reads when audio
    * is playing.
    */
   if (audio_is_active()) return;
#endif  // ENABLE_AUDIO_OUTPUT_SPDIF

    int adc_value_max = 0;
    while (!adc_fifo_is_empty())
    {
        int adc_value = adc_fifo_get();
        if (adc_value > adc_value_max) adc_value_max = adc_value;
    }

    // adc_value = 700mV * 4096 / Vdd
    // => Vdd = 700mV * 4096 / adc_value
    // To avoid wasting time on division, compare against
    // limit directly.
    const int limit = (700 * 4096) / PLATFORM_VDD_WARNING_LIMIT_mV;
    if (adc_value_max > limit)
    {
        // Record the lowest voltage seen, but defer the warning.
        // This avoids spurious messages during power-off and duplicates
        // during brief voltage dips. Each new low restarts the delay.
        int vdd_mV = (700 * 4096) / adc_value_max;
        if (vdd_mV < lowest_vdd_seen - 50)
        {
            pending_warn_time = platform_millis();
            pending_warn_mV = vdd_mV;
        }
    }
    else if (!adc_initial_logged && adc_value_max != 0)
    {
            adc_initial_logged = true;
            int vdd_mV = (700 * 4096) / adc_value_max;
            logmsg("INFO: Pico Voltage: ", (vdd_mV / 1000.0), "V.");
    }

    // Log the pending Vdd warning after the delay has elapsed
    if (pending_warn_time != 0 && (uint32_t)(platform_millis() - pending_warn_time) >= PLATFORM_VDD_WARNING_DELAY_ms)
    {
        logmsg("WARNING: Detected supply voltage drop to ", pending_warn_mV, "mV. Verify power supply is adequate.");
        lowest_vdd_seen = pending_warn_mV;
        pending_warn_time = 0;
    }
#endif // PLATFORM_VDD_WARNING_LIMIT_mV > 0
}

// This function is called for every log message.
void platform_log(const char *s)
{
    if (g_uart_initialized)
    {
        uart_puts(uart0, s);
    }
}

static int g_watchdog_timeout;
static bool g_watchdog_initialized;

static void watchdog_callback(unsigned alarm_num)
{
    g_watchdog_timeout -= 1000;

    if (g_watchdog_timeout < WATCHDOG_CRASH_TIMEOUT - 1000)
    {
        // Been stuck for at least a second, start dumping USB log
        usb_log_poll();
    }

    if (g_watchdog_timeout <= WATCHDOG_CRASH_TIMEOUT - WATCHDOG_BUS_RESET_TIMEOUT)
    {
        if (!scsiDev.resetFlag || !g_scsiHostPhyReset)
        {
            logmsg("--------------");
            logmsg("WATCHDOG TIMEOUT, attempting bus reset");
            logmsg("Platform: ", g_platform_name);
            logmsg("FW Version: ", g_log_firmwareversion);
            logmsg("GPIO states: out ", sio_hw->gpio_out, " oe ", sio_hw->gpio_oe, " in ", sio_hw->gpio_in);
            logmsg("scsiDev.cdb: ", bytearray(scsiDev.cdb, 12));
            logmsg("scsiDev.phase: ", (int)scsiDev.phase);
            // logmsg("oREQ Pin:", SCSI_OUT_REQ);
            // logmsg("oSEL Pin:", SCSI_OUT_SEL);
            scsi_accel_log_state();

            uint32_t msp;
            asm volatile ("MRS %0, msp" : "=r" (msp) );

            uint32_t *p =  (uint32_t*)msp;

            for (int i = 0; i < 8; i++)
            {
            if (p == &__StackTop) break; // End of stack

                logmsg("STACK ", (uint32_t)p, ":    ", p[0], " ", p[1], " ", p[2], " ", p[3]);
                p += 4;
            }

            scsiDev.resetFlag = 1;
            g_scsiHostPhyReset = true;
        }

        if (g_watchdog_timeout <= 0)
        {
            logmsg("--------------");
            logmsg("WATCHDOG TIMEOUT, already attempted bus reset, rebooting");
            logmsg("Platform: ", g_platform_name);
            logmsg("FW Version: ", g_log_firmwareversion);
            logmsg("GPIO states: out ", sio_hw->gpio_out, " oe ", sio_hw->gpio_oe, " in ", sio_hw->gpio_in);
            logmsg("scsiDev.cdb: ", bytearray(scsiDev.cdb, 12));
            logmsg("scsiDev.phase: ", (int)scsiDev.phase);

            uint32_t msp;
            asm volatile ("MRS %0, msp" : "=r" (msp) );
            uint32_t *p =  (uint32_t*)msp;

            for (int i = 0; i < 8; i++)
            {
                if (p == &__StackTop) break; // End of stack

                logmsg("STACK ", (uint32_t)p, ":    ", p[0], " ", p[1], " ", p[2], " ", p[3]);
                p += 4;
            }

            usb_log_poll();

            platform_emergency_log_save();

            platform_boot_to_main_firmware();
        }
    }

    hardware_alarm_set_target(alarm_num, delayed_by_ms(get_absolute_time(), 1000));
}

// This function can be used to periodically reset watchdog timer for crash handling.
// It can also be left empty if the platform does not use a watchdog timer.
void platform_reset_watchdog()
{
    g_watchdog_timeout = WATCHDOG_CRASH_TIMEOUT;

    if (!g_watchdog_initialized)
    {
        int alarm_num = -1;
        for (int i = 0; i < NUM_GENERIC_TIMERS; i++)
        {
            if (!hardware_alarm_is_claimed(i))
            {
                alarm_num = i;
                break;
            }
        }
        if (alarm_num == -1)
        {
            logmsg("No free watchdog hardware alarms to claim");
            return;
        }
        hardware_alarm_claim(alarm_num);
        hardware_alarm_set_callback(alarm_num, &watchdog_callback);
        hardware_alarm_set_target(alarm_num, delayed_by_ms(get_absolute_time(), 1000));
        g_watchdog_initialized = true;
    }

    // USB log is polled here also to make sure any log messages in fault states
    // get passed to USB.
    if (mutex_try_enter(&__usb_mutex, NULL))
    {
        tud_task();
        mutex_exit(&__usb_mutex);
    }
    usb_log_poll();
}

// Delay while still servicing USB (for MSC mode where platform_delay_ms blocks USB)
void platform_delay_ms_with_usb(uint32_t ms)
{
    uint32_t start = time_us_32();
    while ((time_us_32() - start) < (ms * 1000))
    {
        if (mutex_try_enter(&__usb_mutex, NULL))
        {
            tud_task();
            mutex_exit(&__usb_mutex);
        }
    }
}

// Poll function that is called every few milliseconds.
// Can be left empty or used for platform-specific processing.
void platform_poll()
{
    if (mutex_try_enter(&__usb_mutex, NULL))
    {
        tud_task();
        mutex_exit(&__usb_mutex);
    }
    usb_input_poll();
    usb_log_poll();
    adc_poll();

#if PICO_CYW43_SUPPORTED && !defined(BLUESCSI_BOOTLOADER_MAIN)
    if (platform_is_pico_w()) {
        cyw43_arch_poll();
    }
#endif

#if defined(ENABLE_AUDIO_OUTPUT_SPDIF) || defined(ENABLE_AUDIO_OUTPUT_I2S)
    audio_poll();
#endif // ENABLE_AUDIO_OUTPUT_SPDIF
}

void platform_reset_mcu()
{
    watchdog_reboot(0, 0, 2000);
}
bool platform_has_i2c() {
    return is2023a;
}
bool disable_i2c = false;
void platform_disable_i2c() {
    gpio_conf(GPIO_I2C_SCL, GPIO_FUNC_SIO, true, false, false, false, false);
    gpio_conf(GPIO_I2C_SDA, GPIO_FUNC_SIO, true, false, false, false, false);
    disable_i2c = true;
}

uint8_t platform_get_buttons()
{
    uint8_t buttons = 0;

#if defined(ENABLE_AUDIO_OUTPUT_SPDIF)
    // pulled to VCC via resistor, sinking when pressed
    if (!gpio_get(GPIO_EXP_SPARE)) buttons |= 1;
#elif defined(GPIO_EJECT_BTN)
    // EJECT_BTN = 1, SDA = button 2, SCL = button 4
    if (!gpio_get(GPIO_EJECT_BTN)) buttons |= 1;
    if (!gpio_get(GPIO_I2C_SDA))   buttons |= 2;
    if (!gpio_get(GPIO_I2C_SCL))   buttons |= 4;
#elif defined(GPIO_I2C_SDA)
    // SDA = button 1, SCL = button 2
    // if (!gpio_get(GPIO_I2C_SDA)) buttons |= 1;
    // if (!gpio_get(GPIO_I2C_SCL)) buttons |= 2;
#endif // defined(ENABLE_AUDIO_OUTPUT_SPDIF)


#if !(defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE))
    if (!is2023a) { // Pre-2023a boards have buttons on GPIO pins labeled SW1 and SW2
        if (!gpio_get(BUTTON_SW1_PRE202309a)) buttons |= 1;
        if (!gpio_get(BUTTON_SW2_PRE202309a)) buttons |= 2;
    } else if (disable_i2c) // User wants simple buttons instead of an i2c panel
    {
        if (!gpio_get(GPIO_I2C_SCL)) buttons |= 1;
        if (!gpio_get(GPIO_I2C_SDA)) buttons |= 2;
    }
#endif

    static uint8_t debounced_state = 0;
    static uint8_t last_state = 0;
    static uint32_t last_debounce_time = 0;

    if (buttons != last_state) {
        last_debounce_time = platform_millis();
    }

    if ((platform_millis() - last_debounce_time) > 50) { // 50ms debounce
        debounced_state = buttons;
    }

    last_state = buttons;
    return debounced_state;
}


bool platform_has_phy_eject_button()
{
#if defined(BLUESCSI_ULTRA) || defined(BLUESCSI_ULTRA_WIDE)
    return false;  // No physical buttons, intended to be used with front panel board
#else
    // 2023a and later boards have i2c buttons
    return !is2023a || (is2023a && disable_i2c);
#endif
}

/************************************/
/* ROM drive in extra flash space   */
/************************************/

#ifdef PLATFORM_HAS_ROM_DRIVE

# ifndef ROMDRIVE_OFFSET
    // Reserve up to 352 kB for firmware by default.
    #define ROMDRIVE_OFFSET (352 * 1024)
# endif

uint32_t platform_get_romdrive_maxsize()
{
    if (g_flash_chip_size >= ROMDRIVE_OFFSET)
    {
        return g_flash_chip_size - ROMDRIVE_OFFSET;
    }
    else
    {
        // Failed to read flash chip size, default to 2 MB
        return 2048 * 1024 - ROMDRIVE_OFFSET;
    }
}

bool platform_read_romdrive(uint8_t *dest, uint32_t start, uint32_t count)
{
    xip_ctrl_hw->stream_ctr = 0;

    while (!(xip_ctrl_hw->stat & XIP_STAT_FIFO_EMPTY))
    {
        (void) xip_ctrl_hw->stream_fifo;
    }

    xip_ctrl_hw->stream_addr = start + ROMDRIVE_OFFSET;
    xip_ctrl_hw->stream_ctr = count / 4;

    // Transfer happens in multiples of 4 bytes
    assert(start < platform_get_romdrive_maxsize());
    assert((count & 3) == 0);
    assert((((uint32_t)dest) & 3) == 0);

    uint32_t *dest32 = (uint32_t*)dest;
    uint32_t words_remain = count / 4;
    while (words_remain > 0)
    {
        if (!(xip_ctrl_hw->stat & XIP_STAT_FIFO_EMPTY))
        {
            *dest32++ = xip_ctrl_hw->stream_fifo;
            words_remain--;
        }
    }

    return true;
}

bool platform_write_romdrive(const uint8_t *data, uint32_t start, uint32_t count)
{
    assert(start < platform_get_romdrive_maxsize());
    assert((count % PLATFORM_ROMDRIVE_PAGE_SIZE) == 0);

    // XIP is disabled during flashing so interrupts and
    // core1 handlers must be blocked.
    mutex_enter_blocking(&g_core1_mutex);
    uint32_t saved_irq = save_and_disable_interrupts();

    flash_range_erase(start + ROMDRIVE_OFFSET, count);
    flash_range_program(start + ROMDRIVE_OFFSET, data, count);

#ifdef BLUESCSI_MCU_RP23XX
    set_flash_clock();
#endif

    restore_interrupts(saved_irq);
    mutex_exit(&g_core1_mutex);
    return true;
}

#endif // PLATFORM_HAS_ROM_DRIVE


#ifdef RP2MCU_USE_CPU_PARITY
// Dummy parity lookup tables for Wide board
// These are declared in the header but should never be accessed
const uint32_t g_scsi_parity_lookup[256] = {0};
const uint32_t g_scsi_parity_check_lookup[256] = {0};
#else

/**********************************************/
/* Mapping from data bytes to GPIO BOP values */
/**********************************************/

/* A lookup table is the fastest way to calculate parity and convert the IO pin mapping for data bus.
 * For RP2040 we expect that the bits are consecutive and in order.
 * The PIO-based parity scheme also requires that the lookup table is aligned to 512-byte increment.
 * The parity table is placed into SRAM4 area to reduce bus contention.
 */

#define PARITY(n) ((1 ^ (n) ^ ((n)>>1) ^ ((n)>>2) ^ ((n)>>3) ^ ((n)>>4) ^ ((n)>>5) ^ ((n)>>6) ^ ((n)>>7)) & 1)
#ifdef BLUESCSI_ULTRA
# define X(n) (\
    ((n & 0x01) ? 0 : (1 << 0)) | \
    ((n & 0x02) ? 0 : (1 << 1)) | \
    ((n & 0x04) ? 0 : (1 << 2)) | \
    ((n & 0x08) ? 0 : (1 << 3)) | \
    ((n & 0x10) ? 0 : (1 << 4)) | \
    ((n & 0x20) ? 0 : (1 << 5)) | \
    ((n & 0x40) ? 0 : (1 << 6)) | \
    ((n & 0x80) ? 0 : (1 << 7)) | \
    (PARITY(n)  ? 0 : (1 << 8)) \
)
#else
# define X(n) (\
    ((n & 0x01) ? 0 : (1 << SCSI_IO_DB0)) | \
    ((n & 0x02) ? 0 : (1 << SCSI_IO_DB1)) | \
    ((n & 0x04) ? 0 : (1 << SCSI_IO_DB2)) | \
    ((n & 0x08) ? 0 : (1 << SCSI_IO_DB3)) | \
    ((n & 0x10) ? 0 : (1 << SCSI_IO_DB4)) | \
    ((n & 0x20) ? 0 : (1 << SCSI_IO_DB5)) | \
    ((n & 0x40) ? 0 : (1 << SCSI_IO_DB6)) | \
    ((n & 0x80) ? 0 : (1 << SCSI_IO_DB7)) | \
    (PARITY(n)  ? 0 : (1 << SCSI_IO_DBP)) \
)
#endif

const uint16_t g_scsi_parity_lookup[256] __attribute__((aligned(512), section(".scratch_x.parity"))) =
{
    X(0x00), X(0x01), X(0x02), X(0x03), X(0x04), X(0x05), X(0x06), X(0x07), X(0x08), X(0x09), X(0x0a), X(0x0b), X(0x0c), X(0x0d), X(0x0e), X(0x0f),
    X(0x10), X(0x11), X(0x12), X(0x13), X(0x14), X(0x15), X(0x16), X(0x17), X(0x18), X(0x19), X(0x1a), X(0x1b), X(0x1c), X(0x1d), X(0x1e), X(0x1f),
    X(0x20), X(0x21), X(0x22), X(0x23), X(0x24), X(0x25), X(0x26), X(0x27), X(0x28), X(0x29), X(0x2a), X(0x2b), X(0x2c), X(0x2d), X(0x2e), X(0x2f),
    X(0x30), X(0x31), X(0x32), X(0x33), X(0x34), X(0x35), X(0x36), X(0x37), X(0x38), X(0x39), X(0x3a), X(0x3b), X(0x3c), X(0x3d), X(0x3e), X(0x3f),
    X(0x40), X(0x41), X(0x42), X(0x43), X(0x44), X(0x45), X(0x46), X(0x47), X(0x48), X(0x49), X(0x4a), X(0x4b), X(0x4c), X(0x4d), X(0x4e), X(0x4f),
    X(0x50), X(0x51), X(0x52), X(0x53), X(0x54), X(0x55), X(0x56), X(0x57), X(0x58), X(0x59), X(0x5a), X(0x5b), X(0x5c), X(0x5d), X(0x5e), X(0x5f),
    X(0x60), X(0x61), X(0x62), X(0x63), X(0x64), X(0x65), X(0x66), X(0x67), X(0x68), X(0x69), X(0x6a), X(0x6b), X(0x6c), X(0x6d), X(0x6e), X(0x6f),
    X(0x70), X(0x71), X(0x72), X(0x73), X(0x74), X(0x75), X(0x76), X(0x77), X(0x78), X(0x79), X(0x7a), X(0x7b), X(0x7c), X(0x7d), X(0x7e), X(0x7f),
    X(0x80), X(0x81), X(0x82), X(0x83), X(0x84), X(0x85), X(0x86), X(0x87), X(0x88), X(0x89), X(0x8a), X(0x8b), X(0x8c), X(0x8d), X(0x8e), X(0x8f),
    X(0x90), X(0x91), X(0x92), X(0x93), X(0x94), X(0x95), X(0x96), X(0x97), X(0x98), X(0x99), X(0x9a), X(0x9b), X(0x9c), X(0x9d), X(0x9e), X(0x9f),
    X(0xa0), X(0xa1), X(0xa2), X(0xa3), X(0xa4), X(0xa5), X(0xa6), X(0xa7), X(0xa8), X(0xa9), X(0xaa), X(0xab), X(0xac), X(0xad), X(0xae), X(0xaf),
    X(0xb0), X(0xb1), X(0xb2), X(0xb3), X(0xb4), X(0xb5), X(0xb6), X(0xb7), X(0xb8), X(0xb9), X(0xba), X(0xbb), X(0xbc), X(0xbd), X(0xbe), X(0xbf),
    X(0xc0), X(0xc1), X(0xc2), X(0xc3), X(0xc4), X(0xc5), X(0xc6), X(0xc7), X(0xc8), X(0xc9), X(0xca), X(0xcb), X(0xcc), X(0xcd), X(0xce), X(0xcf),
    X(0xd0), X(0xd1), X(0xd2), X(0xd3), X(0xd4), X(0xd5), X(0xd6), X(0xd7), X(0xd8), X(0xd9), X(0xda), X(0xdb), X(0xdc), X(0xdd), X(0xde), X(0xdf),
    X(0xe0), X(0xe1), X(0xe2), X(0xe3), X(0xe4), X(0xe5), X(0xe6), X(0xe7), X(0xe8), X(0xe9), X(0xea), X(0xeb), X(0xec), X(0xed), X(0xee), X(0xef),
    X(0xf0), X(0xf1), X(0xf2), X(0xf3), X(0xf4), X(0xf5), X(0xf6), X(0xf7), X(0xf8), X(0xf9), X(0xfa), X(0xfb), X(0xfc), X(0xfd), X(0xfe), X(0xff)
};

#undef X

/* Similarly, another lookup table is used to verify parity of received data.
 * This table is indexed by the 8 data bits + 1 parity bit from SCSI bus (active low)
 * Each word contains the data byte (inverted to active-high) and a bit indicating whether parity is valid.
 */
#define X(n) (\
    ((n & 0xFF) ^ 0xFF) | \
    (((PARITY(n & 0xFF) ^ (n >> 8)) & 1) << 8) \
)

const uint16_t g_scsi_parity_check_lookup[512] __attribute__((aligned(1024), section(".scratch_x.parity"))) =
{
    X(0x000), X(0x001), X(0x002), X(0x003), X(0x004), X(0x005), X(0x006), X(0x007), X(0x008), X(0x009), X(0x00a), X(0x00b), X(0x00c), X(0x00d), X(0x00e), X(0x00f),
    X(0x010), X(0x011), X(0x012), X(0x013), X(0x014), X(0x015), X(0x016), X(0x017), X(0x018), X(0x019), X(0x01a), X(0x01b), X(0x01c), X(0x01d), X(0x01e), X(0x01f),
    X(0x020), X(0x021), X(0x022), X(0x023), X(0x024), X(0x025), X(0x026), X(0x027), X(0x028), X(0x029), X(0x02a), X(0x02b), X(0x02c), X(0x02d), X(0x02e), X(0x02f),
    X(0x030), X(0x031), X(0x032), X(0x033), X(0x034), X(0x035), X(0x036), X(0x037), X(0x038), X(0x039), X(0x03a), X(0x03b), X(0x03c), X(0x03d), X(0x03e), X(0x03f),
    X(0x040), X(0x041), X(0x042), X(0x043), X(0x044), X(0x045), X(0x046), X(0x047), X(0x048), X(0x049), X(0x04a), X(0x04b), X(0x04c), X(0x04d), X(0x04e), X(0x04f),
    X(0x050), X(0x051), X(0x052), X(0x053), X(0x054), X(0x055), X(0x056), X(0x057), X(0x058), X(0x059), X(0x05a), X(0x05b), X(0x05c), X(0x05d), X(0x05e), X(0x05f),
    X(0x060), X(0x061), X(0x062), X(0x063), X(0x064), X(0x065), X(0x066), X(0x067), X(0x068), X(0x069), X(0x06a), X(0x06b), X(0x06c), X(0x06d), X(0x06e), X(0x06f),
    X(0x070), X(0x071), X(0x072), X(0x073), X(0x074), X(0x075), X(0x076), X(0x077), X(0x078), X(0x079), X(0x07a), X(0x07b), X(0x07c), X(0x07d), X(0x07e), X(0x07f),
    X(0x080), X(0x081), X(0x082), X(0x083), X(0x084), X(0x085), X(0x086), X(0x087), X(0x088), X(0x089), X(0x08a), X(0x08b), X(0x08c), X(0x08d), X(0x08e), X(0x08f),
    X(0x090), X(0x091), X(0x092), X(0x093), X(0x094), X(0x095), X(0x096), X(0x097), X(0x098), X(0x099), X(0x09a), X(0x09b), X(0x09c), X(0x09d), X(0x09e), X(0x09f),
    X(0x0a0), X(0x0a1), X(0x0a2), X(0x0a3), X(0x0a4), X(0x0a5), X(0x0a6), X(0x0a7), X(0x0a8), X(0x0a9), X(0x0aa), X(0x0ab), X(0x0ac), X(0x0ad), X(0x0ae), X(0x0af),
    X(0x0b0), X(0x0b1), X(0x0b2), X(0x0b3), X(0x0b4), X(0x0b5), X(0x0b6), X(0x0b7), X(0x0b8), X(0x0b9), X(0x0ba), X(0x0bb), X(0x0bc), X(0x0bd), X(0x0be), X(0x0bf),
    X(0x0c0), X(0x0c1), X(0x0c2), X(0x0c3), X(0x0c4), X(0x0c5), X(0x0c6), X(0x0c7), X(0x0c8), X(0x0c9), X(0x0ca), X(0x0cb), X(0x0cc), X(0x0cd), X(0x0ce), X(0x0cf),
    X(0x0d0), X(0x0d1), X(0x0d2), X(0x0d3), X(0x0d4), X(0x0d5), X(0x0d6), X(0x0d7), X(0x0d8), X(0x0d9), X(0x0da), X(0x0db), X(0x0dc), X(0x0dd), X(0x0de), X(0x0df),
    X(0x0e0), X(0x0e1), X(0x0e2), X(0x0e3), X(0x0e4), X(0x0e5), X(0x0e6), X(0x0e7), X(0x0e8), X(0x0e9), X(0x0ea), X(0x0eb), X(0x0ec), X(0x0ed), X(0x0ee), X(0x0ef),
    X(0x0f0), X(0x0f1), X(0x0f2), X(0x0f3), X(0x0f4), X(0x0f5), X(0x0f6), X(0x0f7), X(0x0f8), X(0x0f9), X(0x0fa), X(0x0fb), X(0x0fc), X(0x0fd), X(0x0fe), X(0x0ff),
    X(0x100), X(0x101), X(0x102), X(0x103), X(0x104), X(0x105), X(0x106), X(0x107), X(0x108), X(0x109), X(0x10a), X(0x10b), X(0x10c), X(0x10d), X(0x10e), X(0x10f),
    X(0x110), X(0x111), X(0x112), X(0x113), X(0x114), X(0x115), X(0x116), X(0x117), X(0x118), X(0x119), X(0x11a), X(0x11b), X(0x11c), X(0x11d), X(0x11e), X(0x11f),
    X(0x120), X(0x121), X(0x122), X(0x123), X(0x124), X(0x125), X(0x126), X(0x127), X(0x128), X(0x129), X(0x12a), X(0x12b), X(0x12c), X(0x12d), X(0x12e), X(0x12f),
    X(0x130), X(0x131), X(0x132), X(0x133), X(0x134), X(0x135), X(0x136), X(0x137), X(0x138), X(0x139), X(0x13a), X(0x13b), X(0x13c), X(0x13d), X(0x13e), X(0x13f),
    X(0x140), X(0x141), X(0x142), X(0x143), X(0x144), X(0x145), X(0x146), X(0x147), X(0x148), X(0x149), X(0x14a), X(0x14b), X(0x14c), X(0x14d), X(0x14e), X(0x14f),
    X(0x150), X(0x151), X(0x152), X(0x153), X(0x154), X(0x155), X(0x156), X(0x157), X(0x158), X(0x159), X(0x15a), X(0x15b), X(0x15c), X(0x15d), X(0x15e), X(0x15f),
    X(0x160), X(0x161), X(0x162), X(0x163), X(0x164), X(0x165), X(0x166), X(0x167), X(0x168), X(0x169), X(0x16a), X(0x16b), X(0x16c), X(0x16d), X(0x16e), X(0x16f),
    X(0x170), X(0x171), X(0x172), X(0x173), X(0x174), X(0x175), X(0x176), X(0x177), X(0x178), X(0x179), X(0x17a), X(0x17b), X(0x17c), X(0x17d), X(0x17e), X(0x17f),
    X(0x180), X(0x181), X(0x182), X(0x183), X(0x184), X(0x185), X(0x186), X(0x187), X(0x188), X(0x189), X(0x18a), X(0x18b), X(0x18c), X(0x18d), X(0x18e), X(0x18f),
    X(0x190), X(0x191), X(0x192), X(0x193), X(0x194), X(0x195), X(0x196), X(0x197), X(0x198), X(0x199), X(0x19a), X(0x19b), X(0x19c), X(0x19d), X(0x19e), X(0x19f),
    X(0x1a0), X(0x1a1), X(0x1a2), X(0x1a3), X(0x1a4), X(0x1a5), X(0x1a6), X(0x1a7), X(0x1a8), X(0x1a9), X(0x1aa), X(0x1ab), X(0x1ac), X(0x1ad), X(0x1ae), X(0x1af),
    X(0x1b0), X(0x1b1), X(0x1b2), X(0x1b3), X(0x1b4), X(0x1b5), X(0x1b6), X(0x1b7), X(0x1b8), X(0x1b9), X(0x1ba), X(0x1bb), X(0x1bc), X(0x1bd), X(0x1be), X(0x1bf),
    X(0x1c0), X(0x1c1), X(0x1c2), X(0x1c3), X(0x1c4), X(0x1c5), X(0x1c6), X(0x1c7), X(0x1c8), X(0x1c9), X(0x1ca), X(0x1cb), X(0x1cc), X(0x1cd), X(0x1ce), X(0x1cf),
    X(0x1d0), X(0x1d1), X(0x1d2), X(0x1d3), X(0x1d4), X(0x1d5), X(0x1d6), X(0x1d7), X(0x1d8), X(0x1d9), X(0x1da), X(0x1db), X(0x1dc), X(0x1dd), X(0x1de), X(0x1df),
    X(0x1e0), X(0x1e1), X(0x1e2), X(0x1e3), X(0x1e4), X(0x1e5), X(0x1e6), X(0x1e7), X(0x1e8), X(0x1e9), X(0x1ea), X(0x1eb), X(0x1ec), X(0x1ed), X(0x1ee), X(0x1ef),
    X(0x1f0), X(0x1f1), X(0x1f2), X(0x1f3), X(0x1f4), X(0x1f5), X(0x1f6), X(0x1f7), X(0x1f8), X(0x1f9), X(0x1fa), X(0x1fb), X(0x1fc), X(0x1fd), X(0x1fe), X(0x1ff),
};

#undef X

#endif

} /* extern "C" */


#ifdef SD_USE_SDIO
// These functions are not used for SDIO mode but are needed to avoid build error.
void sdCsInit(SdCsPin_t pin) {}
void sdCsWrite(SdCsPin_t pin, bool level) {}

// SDIO configuration for main program
SdioConfig g_sd_sdio_config(DMA_SDIO);

#ifdef SD_USE_RP2350_SDIO
void platform_set_sd_callback(sd_callback_t func, const uint8_t *buffer)
{
    rp2350_sdio_sdfat_set_callback(func, buffer);
}
#endif
#endif
