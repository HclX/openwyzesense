// climate.h for CC13x0 boards with a power-gated Sensirion SHTC3 on I2C0 (wyze_climate: SDA DIO9, SCL DIO10,
// power enable DIO11 active-high). Uses driverlib/i2c.h directly (100 kHz, bounded polling timeouts) and releases
// PowerCC26XX_PERIPH_I2C0 + parks SDA/SCL Hi-Z whenever idle so the MCU sleeps at ~0.7 uA with 0 uA sensor draw.
#include "climate.h"

#include <ti/devices/DeviceFamily.h>
// clang-format off: a TI include path, not a division
#include DeviceFamily_constructPath(driverlib/cpu.h)
#include DeviceFamily_constructPath(driverlib/gpio.h)
#include DeviceFamily_constructPath(driverlib/i2c.h)
#include DeviceFamily_constructPath(driverlib/ioc.h)
#include DeviceFamily_constructPath(driverlib/sys_ctrl.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
// clang-format on
#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC26XX.h>

#include "shtc3.h"

#define SHTC3_CONV_MS     15u      // SHTC3 normal mode max conversion time is 12.1 ms
#define I2C_BUSY_SPIN     100000u  // bounded poll (~10 ms at 48 MHz): a missing/stuck sensor never hangs
#define DELAY_1MS_CYCLES  16000u   // CPUdelay(n) = 3*n cycles; 48 MHz / 3000 = 16000 -> 1.0 ms
#define DELAY_500US_CYCLE 8000u    // ~0.5 ms (SHTC3 wakeup t_WAKEUP max is 240 us)

void climate_init(int sda_dio, int scl_dio, int pwr_dio);

static int sda_pin = -1;
static int scl_pin = -1;
static int pwr_pin = -1;
static bool measuring;

static void park_i2c_pins(uint32_t pull)
{
    uint32_t cfg = IOC_CURRENT_2MA | IOC_STRENGTH_AUTO | pull | IOC_SLEW_DISABLE | IOC_HYST_DISABLE | IOC_NO_EDGE |
                   IOC_INT_DISABLE | IOC_IOMODE_NORMAL | IOC_NO_WAKE_UP | IOC_INPUT_DISABLE;
    IOCPortConfigureSet((uint32_t)sda_pin, IOC_PORT_GPIO, cfg);
    IOCPortConfigureSet((uint32_t)scl_pin, IOC_PORT_GPIO, cfg);
}

static void power_off(void)
{
    park_i2c_pins(IOC_NO_IOPULL);
    if (pwr_pin >= 0) {
        GPIO_clearDio((uint32_t)pwr_pin);
    }
    measuring = false;
}

static void i2c_open(void)
{
    Power_setConstraint(PowerCC26XX_DISALLOW_STANDBY);
    Power_setDependency(PowerCC26XX_PERIPH_I2C0);
    IOCPinTypeI2c(I2C0_BASE, (uint32_t)sda_pin, (uint32_t)scl_pin);
    I2CMasterInitExpClk(I2C0_BASE, SysCtrlClockGet(), false);  // 100 kHz: robust with internal or external pull-ups
}

static void i2c_close(uint32_t park_pull)
{
    I2CMasterDisable(I2C0_BASE);
    park_i2c_pins(park_pull);
    Power_releaseDependency(PowerCC26XX_PERIPH_I2C0);
    Power_releaseConstraint(PowerCC26XX_DISALLOW_STANDBY);
}

static bool i2c_wait(void)
{
    CPUdelay(8);  // let I2C BUSY latch before polling (~500 ns at 48 MHz)
    uint32_t spin = I2C_BUSY_SPIN;
    while (I2CMasterBusy(I2C0_BASE)) {
        if (--spin == 0) {
            return false;
        }
    }
    return I2CMasterErr(I2C0_BASE) == I2C_MASTER_ERR_NONE;
}

static bool i2c_write2(uint8_t b0, uint8_t b1)
{
    I2CMasterSlaveAddrSet(I2C0_BASE, SHTC3_I2C_ADDR, false);
    I2CMasterDataPut(I2C0_BASE, b0);
    I2CMasterControl(I2C0_BASE, I2C_MASTER_CMD_BURST_SEND_START);
    if (!i2c_wait()) {
        I2CMasterControl(I2C0_BASE, I2C_MASTER_CMD_BURST_SEND_ERROR_STOP);
        return false;
    }
    I2CMasterDataPut(I2C0_BASE, b1);
    I2CMasterControl(I2C0_BASE, I2C_MASTER_CMD_BURST_SEND_FINISH);
    if (!i2c_wait()) {
        I2CMasterControl(I2C0_BASE, I2C_MASTER_CMD_BURST_SEND_ERROR_STOP);
        return false;
    }
    return true;
}

static bool i2c_read6(uint8_t out[6])
{
    I2CMasterSlaveAddrSet(I2C0_BASE, SHTC3_I2C_ADDR, true);
    for (int i = 0; i < 6; i++) {
        uint32_t cmd = i == 0   ? I2C_MASTER_CMD_BURST_RECEIVE_START
                       : i == 5 ? I2C_MASTER_CMD_BURST_RECEIVE_FINISH
                                : I2C_MASTER_CMD_BURST_RECEIVE_CONT;
        I2CMasterControl(I2C0_BASE, cmd);
        if (!i2c_wait()) {
            I2CMasterControl(I2C0_BASE, I2C_MASTER_CMD_BURST_RECEIVE_ERROR_STOP);
            return false;
        }
        out[i] = (uint8_t)I2CMasterDataGet(I2C0_BASE);
    }
    return true;
}

void climate_init(int sda_dio, int scl_dio, int pwr_dio)
{
    sda_pin = sda_dio;
    scl_pin = scl_dio;
    pwr_pin = pwr_dio;
    measuring = false;
    if (sda_pin < 0 || scl_pin < 0) {
        return;
    }
    if (pwr_pin >= 0) {
        IOCPinTypeGpioOutput((uint32_t)pwr_pin);
        IOCIODrvStrengthSet((uint32_t)pwr_pin, IOC_CURRENT_8MA, IOC_STRENGTH_MAX);
        GPIO_clearDio((uint32_t)pwr_pin);
    }
    park_i2c_pins(IOC_NO_IOPULL);
}

bool climate_present(void)
{
    return sda_pin >= 0 && scl_pin >= 0;
}

uint32_t climate_start(void)
{
    if (!climate_present()) {
        return 0;
    }
    if (pwr_pin >= 0) {
        GPIO_setDio((uint32_t)pwr_pin);
        CPUdelay(2u * DELAY_1MS_CYCLES);  // 2 ms power-up settle (SHTC3 t_PU max = 240 us)
    }
    i2c_open();
    bool ok = i2c_write2(0x35u, 0x17u);  // SHTC3 Wakeup
    if (ok) {
        CPUdelay(DELAY_500US_CYCLE);     // 0.5 ms wakeup settle (t_WAKEUP max = 240 us)
        ok = i2c_write2(0x58u, 0xE0u);   // Measure RH first, normal mode, clock stretching disabled
    }
    if (!ok) {
        i2c_close(IOC_NO_IOPULL);
        power_off();
        return 0;
    }
    // Keep SDA/SCL pulled high while DIO11 stays high during the 15 ms Standby conversion window.
    i2c_close(IOC_IOPULL_UP);
    measuring = true;
    return SHTC3_CONV_MS;
}

bool climate_finish(int16_t *centi_c, uint8_t *humidity)
{
    if (!climate_present() || !measuring) {
        return false;
    }
    uint8_t raw[6] = {0};
    i2c_open();
    bool ok = i2c_read6(raw);
    i2c_close(IOC_NO_IOPULL);
    power_off();
    return ok && shtc3_decode_rh_first(raw, centi_c, humidity);
}
