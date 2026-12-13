#include <rtthread.h>
#include <rtdevice.h>
#include <drivers/audio.h>
#include "cybsp.h"
#include "cy_smartio.h"
#include "cy_sysclk.h"
#include "cy_gpio.h"
#include "cy_tcpwm_pwm.h"
#include "cycfg_peripherals.h"
#include "cycfg_pins.h"
#include "cycfg_clocks.h"
#include "mtb_hal_spi.h"
#include "feathertalk_smartio_i2s.h"

/*
 * Hardware assignment (see docs/PSE84_SPI_TO_I2S_ROUTES.md):
 *
 *   SCB6      SPI master, used only as a serializer. Its SCLK/MOSI/SS are
 *             wired to the port 11 Smart I/O chip terminals by the Device
 *             Configurator, so this block occupies no GPIO.
 *   SMARTIO   port 11 instance (SMARTIO_PRT11). It rewrites the SPI timing:
 *             DU counts SCK cycles, a LUT toggles WS every 32 cycles and
 *             another LUT delays MOSI by one SCK edge.
 *   TCPWM     group 0 counter generates MCLK through line_compl.
 *
 * The chip-terminal routing and the Smart I/O instance itself are design-time
 * connections and are now part of the generated configuration, see
 * docs/FeatherTalk_ONBOARD_VERIFY.md section 7.
 */

#define FT_SIO_SCB                    SCB6
#define FT_SIO_SCB_IRQn               scb_6_interrupt_IRQn
#define FT_SIO_SMARIO                  SMARTIO_PRT11
/*
 * TCPWM group 0 counter used for the MCLK line. Counter 3 is the only one
 * whose complementary line reaches a free CN5 pad: P11.7 can only carry
 * TCPWM0_LINE_COMPL0 (counter 0, the board's general purpose timer), while
 * P10.5 carries TCPWM0_LINE_COMPL3.
 */
#define FT_SIO_MCLK_CNT                3U

/* I2S pins driven by the Smart I/O instance (port 11). */
#define FT_SIO_PIN_SDO_PORT           GPIO_PRT11
#define FT_SIO_PIN_SDO_PIN            1U
#define FT_SIO_PIN_WS_PORT            GPIO_PRT11
#define FT_SIO_PIN_WS_PIN             3U
#define FT_SIO_PIN_BCLK_PORT          GPIO_PRT11
#define FT_SIO_PIN_BCLK_PIN           5U
/* MCLK pad: P10.5, CN5 pin 18. */
#define FT_SIO_PIN_MCLK_PORT          GPIO_PRT10
#define FT_SIO_PIN_MCLK_PIN           5U

/* MCLK is 256x the frame rate, as required by most audio codecs. */
#define FT_SIO_MCLK_MULTIPLIER         256U

/*
 * Bit clock of the I2S bus. One stereo frame is two 32 bit slots, so the bit
 * clock is 64 times the frame rate. The Device Configurator owns the value
 * (DataRate of the SCB6 personality) and the MTB HAL programs the peripheral
 * clock divider from it, so the firmware only states the wanted bit clock.
 */
#define FT_SIO_BIT_CLOCK_HZ( rate )    ((uint32_t)((rate) * 64U))

static cy_stc_scb_spi_context_t s_scb_context;
static mtb_hal_spi_t s_spi_obj;
static ft_smartio_i2s_status_t s_status;
static bool s_configured;
static volatile bool s_tx_irq_pending;
/* Peripheral clock that actually feeds SCB6, in Hz. */
static uint32_t s_scb_peri_hz;
/* Peripheral clock that actually feeds the MCLK counter, in Hz. */
static uint32_t s_tcpwm_hz;
/* MCLK frequency the counter actually produces, in Hz. */
static uint32_t s_mclk_hz;

/* Bounded wait for a free transmit FIFO slot. The FIFO drains in well under
 * a millisecond, so a few hundred thousand spin iterations are generous. */
#define FT_SIO_FIFO_WAIT_SPINS 100000U
/* One stereo frame is two I2S channels of two SPI words each. */
#define FT_SIO_FRAME_WORDS 4U

static bool ft_sio_wait_tx_space(void)
{
    uint32_t spin = 0U;

    /* One stereo frame is four SPI words (two words per I2S channel), so the
     * FIFO has to have room for all four before the frame is written. */
    while (Cy_SCB_SPI_GetNumInTxFifo(FT_SIO_SCB) >
           (FT_SMARTIO_I2S_SPI_FIFO_DEPTH - FT_SIO_FRAME_WORDS))
    {
        if (spin++ >= FT_SIO_FIFO_WAIT_SPINS) return false;
    }
    return true;
}

/*
 * Smart I/O configuration, mirroring the official
 * mtb-example-psoc-edge-smartio-i2s design:
 *
 *   chip0 = SPI SCLK   -> LUT0 (gated) drives the SCK output
 *   chip1 = SPI MOSI   -> LUT1 (comb)   delays the data line
 *   chip3 = SPI SS     -> LUT2 (comb)   qualifies the frame start
 *   DU                -> LUT3 (gated)  toggles WS every 32 SCK cycles
 *   LUT5               -> LUT0 feedback, comb, shapes the BCLK output
 *
 * The DU counts up and wraps at 63, which with the 4x SPI oversample gives
 * the 32 SCK cycles that make up one 32-bit I2S channel.
 */
/* The Smart I/O configuration is generated, see cycfg_pins.c. */

static void ft_sio_scb_tx_isr(void)
{
    Cy_SCB_ClearTxInterrupt(FT_SIO_SCB, CY_SCB_TX_INTR_LEVEL);
    s_tx_irq_pending = true;
}
void scb_6_interrupt_IRQHandler(void)
{
    ft_sio_scb_tx_isr();
}

rt_err_t ft_sio_scb_interrupt_init(void)
{
    NVIC_ClearPendingIRQ(FT_SIO_SCB_IRQn);
    NVIC_EnableIRQ(FT_SIO_SCB_IRQn);
    Cy_SCB_SetTxInterruptMask(FT_SIO_SCB, CY_SCB_TX_INTR_LEVEL);
    return RT_EOK;
}



/*
 * The Device Configurator owns the peripheral clock tree of this design.
 * Peripheral clock group 1 is rooted at CLK_HF10, which design.modus sources
 * from PLL1 (49.152 MHz) so that audio rates are exact:
 *
 *   divider 24.5 #0 (CYBSP_SMART_IO_CLK_DIV): /4 -> 12.288 MHz
 *       feeds SCB6 (BCLK = 12.288 MHz / 4 = 3.072 MHz, WS = 48.000 kHz)
 *       and the port 11 Smart I/O fabric (4x SCK).
 *   divider 8 #2 (reused from the unused USB OS timer slot): /2 -> 24.576 MHz
 *       feeds TCPWM group 0 counter 3, which divides by 2 to produce
 *       MCLK = 12.288 MHz (256 x Fs).
 *
 * The firmware re-asserts both dividers when the audio path starts so the
 * values cannot be left at stale board defaults, and reads them back to know
 * the exact clock frequencies feeding the serializer and the MCLK counter.
 */
#define FT_SIO_PCLK_GROUP_NUM 1U
#define FT_SIO_PCLK_INST_NUM  0U
#define FT_SIO_SIO_DIV_NUM    0U
#define FT_SIO_MCLK_DIV_NUM   CYBSP_USB_OS_TIMER_CLK_DIV_NUM
#define FT_SIO_PCLK_DIV_GROUP ((en_clk_dst_t)CYBSP_SMART_IO_CLK_DIV_GRP_NUM)

static uint32_t ft_sio_clocks_setup(uint32_t sample_rate)
{
    uint32_t hf_hz;
    uint32_t sio_int;
    uint32_t sio_frac;
    uint32_t mclk_int;
    uint32_t mclk_ctl;

    RT_UNUSED(sample_rate);

    /* Make sure the peripheral clock group root (CLK_HF10) is sourced from
     * PLL1 (49.152 MHz) with no divider, in case another core left it on the
     * 100 MHz CPU clock path. */
    Cy_SysClk_ClkHfSetSource(CY_CFG_SYSCLK_CLKHF10, CY_SYSCLK_CLKHF_IN_CLKPATH1);
    Cy_SysClk_ClkHfSetDivider(CY_CFG_SYSCLK_CLKHF10, CY_SYSCLK_CLKHF_NO_DIVIDE);

    /* The routing itself is done by the generated configuration, but repeating
     * the assignment is harmless and keeps this function independent of the
     * order in which the generated init functions run. */
    Cy_SysClk_PeriPclkAssignDivider((en_clk_dst_t)PCLK_SCB6_CLOCK_SCB_EN,
                                    CY_SYSCLK_DIV_24_5_BIT, FT_SIO_SIO_DIV_NUM);
    Cy_SysClk_PeriPclkAssignDivider(
        (en_clk_dst_t)PCLK_IOSS_CLOCK_SMARTIO_PCLK_POS_EN11,
        CY_SYSCLK_DIV_24_5_BIT, FT_SIO_SIO_DIV_NUM);
    Cy_SysClk_PeriPclkAssignDivider(
        (en_clk_dst_t)PCLK_TCPWM0_CLOCK_COUNTER_EN3,
        CY_SYSCLK_DIV_8_BIT, FT_SIO_MCLK_DIV_NUM);

    /* 49.152 MHz / 4 = 12.288 MHz for SCB6 and the Smart I/O fabric.
     * The register holds (divide - 1), so 3 selects a divide by 4. */
    Cy_SysClk_PeriPclkDisableDivider(FT_SIO_PCLK_DIV_GROUP,
                                     CY_SYSCLK_DIV_24_5_BIT, FT_SIO_SIO_DIV_NUM);
    Cy_SysClk_PeriPclkSetFracDivider(FT_SIO_PCLK_DIV_GROUP,
                                     CY_SYSCLK_DIV_24_5_BIT, FT_SIO_SIO_DIV_NUM,
                                     3U, 0U);
    Cy_SysClk_PeriPclkEnableDivider(FT_SIO_PCLK_DIV_GROUP,
                                    CY_SYSCLK_DIV_24_5_BIT, FT_SIO_SIO_DIV_NUM);

    /* 49.152 MHz / 2 = 24.576 MHz for the MCLK counter. */
    Cy_SysClk_PeriPclkDisableDivider(FT_SIO_PCLK_DIV_GROUP,
                                     CY_SYSCLK_DIV_8_BIT, FT_SIO_MCLK_DIV_NUM);
    Cy_SysClk_PeriPclkSetDivider(FT_SIO_PCLK_DIV_GROUP,
                                 CY_SYSCLK_DIV_8_BIT, FT_SIO_MCLK_DIV_NUM, 1U);
    Cy_SysClk_PeriPclkEnableDivider(FT_SIO_PCLK_DIV_GROUP,
                                    CY_SYSCLK_DIV_8_BIT, FT_SIO_MCLK_DIV_NUM);

    hf_hz = Cy_SysClk_ClkHfGetFrequency(CY_MMIO_SCB6_CLK_HF_NR);

    /* Read the dividers back to know the real clock frequencies. */
    {
        uint32_t div_ctl = PERI_DIV_24_5_CTL(FT_SIO_PCLK_INST_NUM,
                                             FT_SIO_PCLK_GROUP_NUM,
                                             FT_SIO_SIO_DIV_NUM);
        sio_int = (div_ctl & PERI_DIV_24_5_CTL_INT24_DIV_Msk) >>
                  PERI_DIV_24_5_CTL_INT24_DIV_Pos;
        sio_frac = (div_ctl & PERI_DIV_24_5_CTL_FRAC5_DIV_Msk) >>
                   PERI_DIV_24_5_CTL_FRAC5_DIV_Pos;
    }
    mclk_ctl = PERI_DIV_8_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM,
                              FT_SIO_MCLK_DIV_NUM);
    mclk_int = (mclk_ctl & PERI_DIV_8_CTL_INT8_DIV_Msk) >>
               PERI_DIV_8_CTL_INT8_DIV_Pos;

    s_scb_peri_hz = (uint32_t)(((uint64_t)hf_hz * 32U) /
                               (((uint64_t)sio_int + 1U) * 32U + sio_frac));
    s_tcpwm_hz = hf_hz / (mclk_int + 1U);
    return s_scb_peri_hz;
}

/*
 * The I2S signals leave the SoC on port 11:
 *
 *   P11.1  TX_SDO   Smart I/O I/O terminal 1
 *   P11.3  TX_WS    Smart I/O I/O terminal 3
 *   P11.5  TX_BCLK  Smart I/O I/O terminal 5
 *   P11.7  MCLK     TCPWM group 0 counter 2, complementary output
 *
 * The Smart I/O drives the pads itself, so those three pads only need the
 * GPIO output drive mode. MCLK is driven by the TCPWM, so its pad has to
 * select that output in the high speed IO matrix.
 */
static void ft_sio_pads_configure(void)
{
    cy_stc_gpio_pin_config_t pin_config;

    memset(&pin_config, 0, sizeof(pin_config));
    pin_config.outVal = 1U;
    pin_config.driveMode = CY_GPIO_DM_STRONG_IN_OFF;
    pin_config.hsiom = P10_5_TCPWM0_LINE_COMPL3;
    pin_config.intEdge = CY_GPIO_INTR_DISABLE;
    pin_config.intMask = 0UL;
    pin_config.vtrip = CY_GPIO_VTRIP_CMOS;
    pin_config.slewRate = CY_GPIO_SLEW_FAST;
    pin_config.driveSel = CY_GPIO_DRIVE_1_2;

    (void)Cy_GPIO_Pin_Init(FT_SIO_PIN_MCLK_PORT, FT_SIO_PIN_MCLK_PIN, &pin_config);

    /*
     * The SCB6 SPI signals reach the Smart I/O chip terminals through the
     * HSIOM of the corresponding pads. The board pin setup leaves these pads
     * on GPIO, so the chip terminals see the GPIO signal instead of the SPI
     * clock/data/select and the fabric has nothing to work on. Select the
     * SCB6 function explicitly.
     *
     * The Smart I/O drives the output pads (io_out), so the SCB6 does not
     * drive them directly - the HSIOM signal goes through the fabric.
     */
    Cy_GPIO_SetHSIOM(GPIO_PRT11, 0U, P11_0_SCB6_SPI_CLK);
    Cy_GPIO_SetHSIOM(GPIO_PRT11, 1U, P11_1_SCB6_SPI_MOSI);
    Cy_GPIO_SetHSIOM(GPIO_PRT11, 3U, P11_3_SCB6_SPI_SELECT0);
    /* Give the SCB6 clock pad and the Smart I/O output pads a strong driver. */
    pin_config.hsiom = P11_0_SCB6_SPI_CLK;
    (void)Cy_GPIO_Pin_Init(GPIO_PRT11, 0U, &pin_config);
    pin_config.hsiom = P11_1_SCB6_SPI_MOSI;
    (void)Cy_GPIO_Pin_Init(GPIO_PRT11, 1U, &pin_config);
    pin_config.hsiom = P11_3_SCB6_SPI_SELECT0;
    (void)Cy_GPIO_Pin_Init(GPIO_PRT11, 3U, &pin_config);
    pin_config.hsiom = HSIOM_SEL_GPIO;
    (void)Cy_GPIO_Pin_Init(GPIO_PRT11, 5U, &pin_config);
}


static int ft_sio_spi_configure(uint32_t sample_rate)
{
    RT_UNUSED(sample_rate);

    /*
     * The Device Configurator owns the SCB6 configuration, including the bit
     * clock (DataRate of the spi personality). The MTB HAL then programs the
     * peripheral clock divider so that the peripheral clock is the wanted bit
     * clock times the oversample; the SCB divides that down to the bit clock.
     */
    if (Cy_SCB_SPI_Init(FT_SIO_SCB, &SPI_I2S_config, &s_scb_context)
            != CY_SCB_SPI_SUCCESS)
    {
        return -RT_ERROR;
    }

    return RT_EOK;
}

static void ft_sio_mclk_start(uint32_t sample_rate)
{
    uint32_t mclk_hz = sample_rate * FT_SIO_MCLK_MULTIPLIER;
    uint32_t period;

    /*
     * The counter runs from the peripheral clock that was programmed in
     * ft_sio_clocks_setup(), so the period is derived from that and not from
     * a hard coded group frequency.
     */
    if (s_tcpwm_hz == 0U) return;
    period = s_tcpwm_hz / mclk_hz;
    if (period < 2U) period = 2U;

    /*
     * The output lines of a TCPWM counter are configured by the PWM API, not by
     * the counter API: Cy_TCPWM_Counter_Init() only sets the counter itself,
     * so the line_compl output stayed unconfigured and P10.5 never toggled.
     * The Device Configurator generates the PWM configuration of the MCLK timer
     * (CYBSP_MCLK_TIMER_config), so use that one instead of a hand built
     * counter configuration.
     */
    {
        cy_stc_tcpwm_pwm_config_t pwm_config = CYBSP_MCLK_TIMER_config;
        cy_en_tcpwm_status_t status;

        /* Keep the duty cycle at 50 % whatever the design time period is. */
        pwm_config.period0 = period - 1U;
        pwm_config.compare0 = period / 2U;

        status = Cy_TCPWM_PWM_Init(TCPWM0, FT_SIO_MCLK_CNT, &pwm_config);
        if (status == CY_TCPWM_SUCCESS)
        {
            /*
             * The counter does not start by itself: the start trigger is
             * disabled in the design, so it has to be triggered explicitly the
             * same way the board starts its own PWM outputs.
             */
            Cy_TCPWM_PWM_Enable(TCPWM0, FT_SIO_MCLK_CNT);
            Cy_TCPWM_TriggerStart_Single(TCPWM0, FT_SIO_MCLK_CNT);
            s_mclk_hz = s_tcpwm_hz / period;
            /* Re-assert the pad selection as well: P10.5 is shared with the
             * Ethernet RX_CTL function on the board. */
            Cy_GPIO_SetHSIOM(FT_SIO_PIN_MCLK_PORT, FT_SIO_PIN_MCLK_PIN,
                             P10_5_TCPWM0_LINE_COMPL3);
        }
        rt_kprintf("smartio-i2s: MCLK init=%d, %lu Hz (counter clock %lu Hz)\n",
                   (int)status,
                   (unsigned long)s_mclk_hz,
                   (unsigned long)s_tcpwm_hz);
    }
}

static int ft_smartio_i2s_configure(uint32_t sample_rate)
{
    cy_en_smartio_status_t smartio_status;

    (void)ft_sio_clocks_setup(sample_rate);

    ft_sio_pads_configure();

    smartio_status = Cy_SmartIO_Init(FT_SIO_SMARIO, &CYBSP_SMART_IO_11_config);
    if (smartio_status != CY_SMARTIO_SUCCESS)
    {
        s_status.last_error = -RT_ERROR;
        rt_kprintf("smartio-i2s: Smart I/O init failed (%d)\n", (int)smartio_status);
        return -RT_ERROR;
    }

    if (ft_sio_spi_configure(sample_rate) != RT_EOK)
    {
        s_status.last_error = -RT_ERROR;
        rt_kprintf("smartio-i2s: SPI init failed\n");
        return -RT_ERROR;
    }

    ft_sio_mclk_start(sample_rate);

    Cy_SmartIO_Enable(FT_SIO_SMARIO);
    Cy_SCB_SPI_Enable(FT_SIO_SCB);

    s_status.sample_rate = sample_rate;
    s_status.last_error = RT_EOK;
    s_configured = true;

    rt_kprintf("smartio-i2s: ready, %lu Hz, bit clock %lu Hz, MCLK %lu Hz, SPI peri %lu Hz\n",
               (unsigned long)sample_rate,
               (unsigned long)FT_SIO_BIT_CLOCK_HZ(sample_rate),
               (unsigned long)(sample_rate * FT_SIO_MCLK_MULTIPLIER),
               (unsigned long)s_scb_peri_hz);
    return RT_EOK;
}

int ft_smartio_i2s_init(uint32_t sample_rate)
{
    if (sample_rate == 0U) return -RT_EINVAL;

    memset(&s_status, 0, sizeof(s_status));

    if (ft_smartio_i2s_configure(sample_rate) != RT_EOK) return -RT_ERROR;

    s_status.initialized = true;
    return RT_EOK;
}

int ft_smartio_i2s_reconfigure(uint32_t sample_rate)
{
    if (sample_rate == 0U) return -RT_EINVAL;
    if (!s_configured) return -RT_ENOSYS;

    if (s_status.sample_rate == sample_rate) return RT_EOK;

    /* The stream rate changed, so the SPI bit clock and the MCLK generator
     * have to follow. The counters are kept so the status stays meaningful. */
    if (ft_smartio_i2s_configure(sample_rate) != RT_EOK) return -RT_ERROR;

    rt_kprintf("smartio-i2s: reconfigured to %lu Hz\n", (unsigned long)sample_rate);
    return RT_EOK;
}

int ft_smartio_i2s_enable(void)
{
    if (!s_configured) return -RT_ENOSYS;
    Cy_SmartIO_Enable(FT_SIO_SMARIO);
    Cy_SCB_SPI_Enable(FT_SIO_SCB);
    s_status.streaming = true;
    return RT_EOK;
}

int ft_smartio_i2s_disable(void)
{
    if (!s_configured) return -RT_ENOSYS;
    Cy_SCB_SPI_Disable(FT_SIO_SCB, &s_scb_context);
    Cy_SmartIO_Disable(FT_SIO_SMARIO);
    s_status.streaming = false;
    return RT_EOK;
}

int ft_smartio_i2s_write(const int16_t *samples, size_t sample_count)
{
    size_t index;
    size_t words = 0U;

    if (!s_configured) return -RT_ENOSYS;
    if (samples == RT_NULL || sample_count == 0U) return -RT_EINVAL;

    for (index = 0U; index < sample_count; index += 2U)
    {
        int16_t left = samples[index];
        int16_t right = (index + 1U < sample_count) ? samples[index + 1U] : left;
        uint32_t left_slot = (uint32_t)((uint16_t)left) << 16U;
        uint32_t right_slot = (uint32_t)((uint16_t)right) << 16U;

        /*
         * The transmit FIFO only holds a couple of milliseconds of audio, and
         * the caller hands over the stream in USB sized chunks. The FIFO
         * therefore has to be paced, otherwise everything that does not fit is
         * thrown away.
         */
        if (!ft_sio_wait_tx_space())
        {
            s_status.dropped += (sample_count - index) / 2U;
            s_status.fifo_timeouts++;
            s_status.words_sent += words;
            s_status.last_error = -RT_EBUSY;
            return -RT_EBUSY;
        }

        /*
         * One I2S channel is one 32 bit slot, and the slot goes out as two
         * 16 bit SPI words, the same way the official example does it. The 16
         * bit sample sits in the upper half of the slot (MSB aligned), so a
         * codec that is configured for 32 bit I2S receives the original full
         * scale value. Smart I/O delays MOSI by one SCK edge, which puts the
         * data bit where an I2S receiver expects it.
         *
         * The two channels are two separate slots: the word select toggles
         * every 32 SCK, i.e. every two SPI words, so the left channel has to
         * be finished before the right one starts.
         */
        if (Cy_SCB_SPI_Write(FT_SIO_SCB, (left_slot >> 16U)) == 0U ||
            Cy_SCB_SPI_Write(FT_SIO_SCB, (left_slot & 0xFFFFU)) == 0U ||
            Cy_SCB_SPI_Write(FT_SIO_SCB, (right_slot >> 16U)) == 0U ||
            Cy_SCB_SPI_Write(FT_SIO_SCB, (right_slot & 0xFFFFU)) == 0U)
        {
            s_status.underruns++;
            s_status.dropped += (sample_count - index) / 2U;
            s_status.words_sent += words;
            s_status.last_error = -RT_EBUSY;
            return -RT_EBUSY;
        }
        words += 4U;
        s_status.frames_sent++;
    }

    s_status.words_sent += words;
    s_status.last_error = RT_EOK;
    return RT_EOK;
}

int ft_smartio_i2s_get_status(ft_smartio_i2s_status_t *status)
{
    if (status == RT_NULL) return -RT_EINVAL;
    *status = s_status;
    return RT_EOK;
}

#ifdef RT_USING_MSH
static int ft_sio_reg_msh(int argc, char **argv)
{
    RT_UNUSED(argc);
    RT_UNUSED(argv);
    rt_kprintf("sio: scb status=0x%08x spi_status=0x%08x spi_ctrl=0x%08x fifo=%lu\\n",
               SCB6->STATUS, SCB6->SPI_STATUS, SCB6->SPI_CTRL,
               (unsigned long)Cy_SCB_SPI_GetNumInTxFifo(FT_SIO_SCB));
    rt_kprintf("sio: smartio ctl=0x%08x enabled=%u clk_src=%u\\n",
               SMARTIO_PRT11->CTL,
               (unsigned)((SMARTIO_PRT11->CTL & SMARTIO_PRT_CTL_ENABLED_Msk) != 0U),
               (unsigned)((SMARTIO_PRT11->CTL & SMARTIO_PRT_CTL_CLOCK_SRC_Msk) >>
                          SMARTIO_PRT_CTL_CLOCK_SRC_Pos));
    rt_kprintf("sio: hfclk=%lu Hz  HF10 mux=%u div=%u sel_reg=0x%08x\\n",
               (unsigned long)Cy_SysClk_ClkHfGetFrequency(CY_MMIO_SCB6_CLK_HF_NR),
               (unsigned)Cy_SysClk_ClkHfGetSource(CY_CFG_SYSCLK_CLKHF10),
               (unsigned)Cy_SysClk_ClkHfGetDivider(CY_CFG_SYSCLK_CLKHF10),
               SRSS_CLK_ROOT_SELECT[CY_CFG_SYSCLK_CLKHF10]);
    {
        /* HSIOM of the pads that feed / leave the Smart I/O. */
        rt_kprintf("sio: hsiom P11.0=%lu P11.1=%lu P11.3=%lu P11.5=%lu P10.5=%lu\\n",
                   (unsigned long)Cy_GPIO_GetHSIOM(GPIO_PRT11, 0U),
                   (unsigned long)Cy_GPIO_GetHSIOM(GPIO_PRT11, 1U),
                   (unsigned long)Cy_GPIO_GetHSIOM(GPIO_PRT11, 3U),
                   (unsigned long)Cy_GPIO_GetHSIOM(GPIO_PRT11, 5U),
                   (unsigned long)Cy_GPIO_GetHSIOM(GPIO_PRT10, 5U));
        /* Smart I/O LUT input selects and the data unit. */
        rt_kprintf("sio: lut0_sel=0x%08x lut1_sel=0x%08x lut3_sel=0x%08x lut5_sel=0x%08x\\n",
                   SMARTIO_PRT11->LUT_SEL[0], SMARTIO_PRT11->LUT_SEL[1],
                   SMARTIO_PRT11->LUT_SEL[3], SMARTIO_PRT11->LUT_SEL[5]);
        rt_kprintf("sio: du_sel=0x%08x du_ctl=0x%08x sync=0x%08x\\n",
                   SMARTIO_PRT11->DU_SEL, SMARTIO_PRT11->DU_CTL,
                   SMARTIO_PRT11->SYNC_CTL);
    }
    {
        /* Peripheral clock state of the three blocks that share the divider. */
        uint32_t peri_sio = (uint32_t)(PCLK_IOSS_CLOCK_SMARTIO_PCLK_POS_EN11 &
                                       PERI_PCLK_PERI_NUM_Msk);
        uint32_t peri_scb = (uint32_t)(PCLK_SCB6_CLOCK_SCB_EN &
                                       PERI_PCLK_PERI_NUM_Msk);
        uint32_t peri_mclk = (uint32_t)(PCLK_TCPWM0_CLOCK_COUNTER_EN3 &
                                        PERI_PCLK_PERI_NUM_Msk);

        rt_kprintf("sio: div24_5 gr1#0=0x%08x div8#%u=0x%08x  clkctl sio=0x%08x scb6=0x%08x mclk=0x%08x\\n",
                   PERI_DIV_24_5_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM, FT_SIO_SIO_DIV_NUM),
                   (unsigned)FT_SIO_MCLK_DIV_NUM,
                   PERI_DIV_8_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM, FT_SIO_MCLK_DIV_NUM),
                   PERI_CLOCK_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM, peri_sio),
                   PERI_CLOCK_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM, peri_scb),
                   PERI_CLOCK_CTL(FT_SIO_PCLK_INST_NUM, FT_SIO_PCLK_GROUP_NUM, peri_mclk));
        rt_kprintf("sio: mclk cnt ctrl=0x%08x counter=0x%08x period=0x%08x cc0=0x%08x\\n",
                   TCPWM0->GRP[0].CNT[FT_SIO_MCLK_CNT].CTRL,
                   TCPWM0->GRP[0].CNT[FT_SIO_MCLK_CNT].COUNTER,
                   TCPWM0->GRP[0].CNT[FT_SIO_MCLK_CNT].PERIOD,
                   TCPWM0->GRP[0].CNT[FT_SIO_MCLK_CNT].CC0);
        rt_kprintf("sio: assigned sio=%lu scb6=%lu  peri clock %lu Hz  mclk %lu Hz\n",
                   (unsigned long)Cy_SysClk_PeriPclkGetAssignedDivider(
                       (en_clk_dst_t)PCLK_IOSS_CLOCK_SMARTIO_PCLK_POS_EN11),
                   (unsigned long)Cy_SysClk_PeriPclkGetAssignedDivider(
                       (en_clk_dst_t)PCLK_SCB6_CLOCK_SCB_EN),
                   (unsigned long)s_scb_peri_hz,
                   (unsigned long)s_mclk_hz);
    }
    {
        uint32_t du1 = SMARTIO_PRT11->DATA & 0xFFU;
        uint32_t du2;
        volatile uint32_t spin = 0U;
        while (spin < 300000U) { spin++; }
        du2 = SMARTIO_PRT11->DATA & 0xFFU;
        rt_kprintf("sio: smartio du=%lu -> %lu (fabric clock %s)\\n",
                   (unsigned long)du1, (unsigned long)du2,
                   (du1 == du2) ? "STUCK" : "RUNNING");
    }
    return 0;
}
MSH_CMD_EXPORT_ALIAS(ft_sio_reg_msh, ft_sio_reg,
                     show Smart I/O / SCB6 registers);
#endif
#ifdef RT_USING_MSH
static int ft_smartio_i2s_msh(int argc, char **argv)
{
    ft_smartio_i2s_status_t status;

    RT_UNUSED(argc);
    RT_UNUSED(argv);
    (void)ft_smartio_i2s_get_status(&status);
    rt_kprintf("smartio-i2s: %s, %lu Hz, frames=%lu, words=%lu, dropped=%lu, timeouts=%lu, underruns=%lu, err=%d\n",
               status.initialized ? "ready" : "not initialized",
               (unsigned long)status.sample_rate,
               (unsigned long)status.frames_sent,
               (unsigned long)status.words_sent,
               (unsigned long)status.dropped,
               (unsigned long)status.fifo_timeouts,
               (unsigned long)status.underruns,
               status.last_error);
    if (s_configured)
    {
        rt_kprintf("smartio-i2s: SCB6 peri=%lu Hz txfifo=%lu\n",
                   (unsigned long)s_scb_peri_hz,
                   (unsigned long)Cy_SCB_SPI_GetNumInTxFifo(FT_SIO_SCB));
    }
    return status.last_error;
}
MSH_CMD_EXPORT_ALIAS(ft_smartio_i2s_msh, ft_smartio_i2s,
                     show Smart I/O I2S controller status.);
#endif
