/* 0.96" 80x160 IPS 点亮程序（ST7735S，4 线 SPI）
 *
 * 目标：STM32F103C8T6（含兼容片）。不依赖 CMSIS / HAL，直接写寄存器，
 *       拖进烧录器就能编译烧录。
 *
 * 接线（默认值，改下面的宏就能换脚）：
 *   VCC  -> 3.3V        （不要接 5V，F103 的 IO 也吃不消）
 *   GND  -> GND
 *   SCL  -> PA5   SPI1_SCK
 *   SDA  -> PA7   SPI1_MOSI
 *   RES  -> PA2
 *   DC   -> PA3
 *   CS   -> PA4
 *   BL   -> 见下面说明。有些模块 BLK 是背光正极（接 3.3V 亮），
 *           有些是负极（BLK 要接 GND 才亮，接 3.3V 反而全黑）
 *
 * 上电后应该看到：红 → 绿 → 蓝 → 三色横条，循环。
 */

#include <stdint.h>

/* ---------------------------------------------------------------- 引脚 */

#define USE_HW_SPI   1        /* 1 = 用硬件 SPI1（SCK/MOSI 固定 PA5/PA7）
                                 0 = 软件 SPI（任何脚都行，慢一些） */
#define BL_ON_PIN    0        /* 1 = 背光接在 PA1 由程序点亮，0 = 背光直接接 3.3V */

#define SCK_PORT     0        /* 0=PA, 1=PB（仅软件 SPI 时有效） */
#define MOSI_PORT    0
#define SCK_PIN      5
#define MOSI_PIN     7
#define RES_PORT     0
#define RES_PIN      2
#define DC_PORT      0
#define DC_PIN       3
#define CS_PORT      0
#define CS_PIN       4
#define BL_PORT      0
#define BL_PIN       1

/* 面板固定按竖屏 80x160 驱动——这套窗口寻址是实测可靠的。
 * 横屏不靠 MADCTL 的 MV 位（那个在这屏上会写成斜线），
 * 而是在画字时把坐标转置再加 180° 翻转。 */
#define X_OFF       25
#define Y_OFF        2
#define W           80
#define H          160
#define MADCTL_VAL  0xC8

#define LAND_W     160        /* 逻辑画面：160x80 横屏 */
#define LAND_H      80

#define FLIP180      1        /* 1 = 画面整体再转 180° */
#define GLYPH       64        /* 字模直接就是 64x64，不再放大，笔画是锐的 */
#define LCD_INVERT   0        /* 1 = 发 INVON(0x21)，0 = 发 INVOFF(0x20) */

/* 显存 132x162。打开 MV 之后行列地址是对调的，整片刷的时候
 * 列范围要写成 0..161、行范围 0..131，否则窗口比实际大，写进去会绕回 */
#define VRAM_X 132
#define VRAM_Y 162

/* ---------------------------------------------------------------- 寄存器 */

#define RCC_APB2ENR (*(volatile uint32_t *)0x40021018)
#define RCC_CR      (*(volatile uint32_t *)0x40021000)
#define RCC_CFGR    (*(volatile uint32_t *)0x40021004)
#define FLASH_ACR   (*(volatile uint32_t *)0x40022000)

#define GPIOA_CRL   (*(volatile uint32_t *)0x40010800)
#define GPIOA_CRH   (*(volatile uint32_t *)0x40010804)
#define GPIOA_ODR   (*(volatile uint32_t *)0x4001080C)
#define GPIOA_BSRR  (*(volatile uint32_t *)0x40010810)

#define GPIOB_CRL   (*(volatile uint32_t *)0x40010C00)
#define GPIOB_CRH   (*(volatile uint32_t *)0x40010C04)
#define GPIOB_ODR   (*(volatile uint32_t *)0x40010C0C)
#define GPIOB_BSRR  (*(volatile uint32_t *)0x40010C10)

#define GPIOC_CRL   (*(volatile uint32_t *)0x40011000)
#define GPIOC_CRH   (*(volatile uint32_t *)0x40011004)
#define GPIOC_BSRR  (*(volatile uint32_t *)0x40011010)

#define SPI1_CR1    (*(volatile uint32_t *)0x40013000)
#define SPI1_SR     (*(volatile uint32_t *)0x40013008)
#define SPI1_DR     (*(volatile uint32_t *)0x4001300C)

#define SPI_SR_TXE  (1u << 1)
#define SPI_SR_BSY  (1u << 7)

/* ---------------------------------------------------------------- 工具 */

__attribute__((unused))
static void delay_loop(volatile uint32_t n)
{
    while (n--) __asm__("nop");
}

/* 上电默认是内部 HSI 8MHz。用 HSI/2 × 16 = 64MHz 跑起来，
 * 不然 SPI 只有 2MHz、delay 也不准。（内置启动文件不调 SystemInit） */
static void clock_init(void)
{
    FLASH_ACR = (1u << 4) | 0x2;        /* 预取 + 2 等待周期（>48MHz 必须） */

    RCC_CFGR &= ~(0xFu << 18);
    RCC_CFGR |= (0xEu << 18);           /* PLLMUL = ×16 */
    RCC_CFGR &= ~(1u << 16);            /* PLLSRC = HSI/2 = 4MHz */
    RCC_CR |= (1u << 24);               /* PLLON */
    while (!(RCC_CR & (1u << 25))) { }  /* 等 PLL 锁定 */

    RCC_CFGR = (RCC_CFGR & ~0x3u) | 0x2u;         /* SW = PLL */
    while (((RCC_CFGR >> 2) & 0x3u) != 0x2u) { }  /* 等切换完成 */

    RCC_CFGR |= (1u << 10);             /* APB1 = /2（上限 36MHz） */
}

static volatile uint32_t g_ms;          /* 1ms 递增，由 SysTick 中断维护 */

#define SYST_CSR (*(volatile uint32_t *)0xE000E010)
#define SYST_RVR (*(volatile uint32_t *)0xE000E014)
#define SYST_CVR (*(volatile uint32_t *)0xE000E018)

void SysTick_Handler(void)              /* 覆盖 startup 里的 weak 别名 */
{
    g_ms++;
}

static void systick_init(void)
{
    SYST_RVR = 64000u - 1u;             /* 64MHz / 1000 = 1ms */
    SYST_CVR = 0;
    SYST_CSR = 7u;                      /* 处理器时钟 + 中断 + 使能 */
}

/* 以前用空循环凑时间，结果「毫秒」比真实的慢好几倍，
 * 5 秒的首测实际要等二十秒。现在老老实实数 SysTick。 */
static void delay_ms(uint32_t ms)
{
    uint32_t t0 = g_ms;
    while ((g_ms - t0) < ms) { }
}

/* 低 8 脚在 CRL，高 8 脚在 CRH；port: 0=PA 1=PB 2=PC */
static void gpio_mode(int port, int pin, uint32_t cfg)
{
    volatile uint32_t *cr;
    if (port == 0)      cr = (pin < 8) ? &GPIOA_CRL : &GPIOA_CRH;
    else if (port == 1) cr = (pin < 8) ? &GPIOB_CRL : &GPIOB_CRH;
    else                cr = (pin < 8) ? &GPIOC_CRL : &GPIOC_CRH;

    uint32_t v = *cr;
    int shift = (pin & 7) * 4;
    v &= ~(0xFu << shift);
    v |= (cfg << shift);
    *cr = v;
}

static void pin_high(int port, int pin)
{
    if (port == 0)      GPIOA_BSRR = (1u << pin);
    else if (port == 1) GPIOB_BSRR = (1u << pin);
    else                GPIOC_BSRR = (1u << pin);
}

static void pin_low(int port, int pin)
{
    if (port == 0)      GPIOA_BSRR = (1u << (pin + 16));
    else if (port == 1) GPIOB_BSRR = (1u << (pin + 16));
    else                GPIOC_BSRR = (1u << (pin + 16));
}

#define CS_L()   pin_low(CS_PORT, CS_PIN)
#define CS_H()   pin_high(CS_PORT, CS_PIN)
#define DC_CMD() pin_low(DC_PORT, DC_PIN)
#define DC_DAT() pin_high(DC_PORT, DC_PIN)
#define RES_L()  pin_low(RES_PORT, RES_PIN)
#define RES_H()  pin_high(RES_PORT, RES_PIN)

/* ---------------------------------------------------------------- SPI */

#if USE_HW_SPI

static void spi_init(void)
{
    /* PA5=SCK, PA7=MOSI 复用推挽 50MHz；其余控制脚普通推挽 */
    gpio_mode(SCK_PORT,  SCK_PIN,  0xB);
    gpio_mode(MOSI_PORT, MOSI_PIN, 0xB);
    gpio_mode(RES_PORT,  RES_PIN,  0x3);
    gpio_mode(DC_PORT,   DC_PIN,   0x3);
    gpio_mode(CS_PORT,   CS_PIN,   0x3);
#if BL_ON_PIN
    gpio_mode(BL_PORT,   BL_PIN,   0x3);
#endif

    RCC_APB2ENR |= (1u << 2) | (1u << 12);   /* GPIOA + SPI1 */

    /* 主机 / 8bit / mode0 / fPCLK2 分频 4 = 16MHz / 软件 NSS
     * 线短、焊得牢才能上 16MHz；杜邦线太长出现局部花屏就改回 (3u<<3)（/8 = 8MHz）*/
    SPI1_CR1 = (1u << 9) | (1u << 8) | (1u << 2) | (1u << 6) | (1u << 3);
}

static inline void spi_tx(uint8_t b)
{
    while (!(SPI1_SR & SPI_SR_TXE)) { }
    *(volatile uint8_t *)&SPI1_DR = b;
}

static void spi_wait_idle(void)
{
    while (SPI1_SR & SPI_SR_BSY) { }
}

#else   /* 软件 SPI：任意 GPIO，慢一些但接线自由 */

static void spi_init(void)
{
    gpio_mode(SCK_PORT,  SCK_PIN,  0x3);
    gpio_mode(MOSI_PORT, MOSI_PIN, 0x3);
    gpio_mode(RES_PORT,  RES_PIN,  0x3);
    gpio_mode(DC_PORT,   DC_PIN,   0x3);
    gpio_mode(CS_PORT,   CS_PIN,   0x3);
#if BL_ON_PIN
    gpio_mode(BL_PORT,   BL_PIN,   0x3);
#endif
    RCC_APB2ENR |= (1u << 2) | (1u << 3);
    pin_low(SCK_PORT, SCK_PIN);
}

static inline void spi_tx(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        if (b & (1u << i)) pin_high(MOSI_PORT, MOSI_PIN);
        else               pin_low(MOSI_PORT, MOSI_PIN);
        pin_high(SCK_PORT, SCK_PIN);
        __asm__("nop");
        pin_low(SCK_PORT, SCK_PIN);
    }
}

static void spi_wait_idle(void) { }

#endif

/* ---------------------------------------------------------------- ST7735 */

static void wr_cmd(uint8_t c)
{
    DC_CMD();
    CS_L();
    spi_tx(c);
    spi_wait_idle();
    CS_H();
}

static void wr_data(uint8_t d)
{
    DC_DAT();
    CS_L();
    spi_tx(d);
    spi_wait_idle();
    CS_H();
}

static void wr_cmd_data(uint8_t c, const uint8_t *p, uint32_t n)
{
    wr_cmd(c);
    DC_DAT();
    CS_L();
    for (uint32_t i = 0; i < n; i++) spi_tx(p[i]);
    spi_wait_idle();
    CS_H();
}

static void set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t b[4];

    x0 += X_OFF; x1 += X_OFF;
    y0 += Y_OFF; y1 += Y_OFF;

    b[0] = x0 >> 8; b[1] = x0 & 0xFF; b[2] = x1 >> 8; b[3] = x1 & 0xFF;
    wr_cmd_data(0x2A, b, 4);            /* CASET */
    b[0] = y0 >> 8; b[1] = y0 & 0xFF; b[2] = y1 >> 8; b[3] = y1 & 0xFF;
    wr_cmd_data(0x2B, b, 4);            /* RASET */
    wr_cmd(0x2C);                        /* RAMWR */
}

static void lcd_init(void)
{
    static const uint8_t frmctr[]   = { 0x01, 0x2C, 0x2D };
    static const uint8_t frmctr3[]  = { 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D };
    static const uint8_t pwctr1[]   = { 0xA2, 0x02, 0x84 };
    static const uint8_t pwctr3[]   = { 0x0A, 0x00 };
    static const uint8_t pwctr4[]   = { 0x8A, 0x2A };
    static const uint8_t pwctr5[]   = { 0x8A, 0xEE };
    static const uint8_t gmctrp1[]  = { 0x02, 0x1c, 0x07, 0x12, 0x37, 0x32, 0x29,
                                        0x2d, 0x29, 0x25, 0x2b, 0x39, 0x00, 0x01, 0x03, 0x10 };
    static const uint8_t gmctrn1[]  = { 0x03, 0x1d, 0x07, 0x06, 0x2e, 0x2c, 0x29,
                                        0x2d, 0x2e, 0x2e, 0x37, 0x3f, 0x00, 0x00, 0x02, 0x10 };

    RES_H(); delay_ms(5);
    RES_L(); delay_ms(20);
    RES_H(); delay_ms(120);

    wr_cmd(0x01); delay_ms(120);        /* SWRESET */
    wr_cmd(0x11); delay_ms(120);        /* SLPOUT */

    wr_cmd_data(0xB1, frmctr, 3);       /* FRMCTR1 */
    wr_cmd_data(0xB2, frmctr, 3);
    wr_cmd_data(0xB3, frmctr3, 6);
    wr_cmd(0xB4); wr_data(0x07);        /* INVCTR */

    wr_cmd_data(0xC0, pwctr1, 3);       /* PWCTR1 */
    wr_cmd(0xC1); wr_data(0xC5);        /* PWCTR2 */
    wr_cmd_data(0xC2, pwctr3, 2);
    wr_cmd_data(0xC3, pwctr4, 2);
    wr_cmd_data(0xC4, pwctr5, 2);
    wr_cmd(0xC5); wr_data(0x0E);        /* VMCTR1 */

    /* 红色 0xF800 反相后是 0x07FF（青）。显示青色就说明这里要 INVON */
#if LCD_INVERT
    wr_cmd(0x21);                       /* INVON：面板整体反相 */
#else
    wr_cmd(0x20);                       /* INVOFF：发什么显什么 */
#endif
    wr_cmd(0x36); wr_data(MADCTL_VAL);  /* MADCTL */
    wr_cmd(0x3A); wr_data(0x05);        /* COLMOD: 16bit RGB565 */

    set_window(0, 0, W - 1, H - 1);

    wr_cmd_data(0xE0, gmctrp1, 16);
    wr_cmd_data(0xE1, gmctrn1, 16);

    wr_cmd(0x13); delay_ms(10);         /* NORON */
    wr_cmd(0x29); delay_ms(100);        /* DISPON */
}

/* ---------------------------------------------------------------- 画图 */

/* 不叠加偏移的窗口设置，坐标就是显存绝对坐标 */
static void set_window_raw(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t b[4];

    b[0] = x0 >> 8; b[1] = x0 & 0xFF; b[2] = x1 >> 8; b[3] = x1 & 0xFF;
    wr_cmd_data(0x2A, b, 4);
    b[0] = y0 >> 8; b[1] = y0 & 0xFF; b[2] = y1 >> 8; b[3] = y1 & 0xFF;
    wr_cmd_data(0x2B, b, 4);
    wr_cmd(0x2C);
}

/* 刷满整块显存（132x162）。可视区之外的那些行/列也一并写掉，
 * 屏边就不会留一条上电乱码。 */
static void fill_ram(uint16_t color)
{
    uint8_t hi = color >> 8, lo = color & 0xFF;

    set_window_raw(0, 0, VRAM_X - 1, VRAM_Y - 1);
    DC_DAT();
    CS_L();
    for (uint32_t i = 0; i < (uint32_t)VRAM_X * VRAM_Y; i++) {
        spi_tx(hi);
        spi_tx(lo);
    }
    spi_wait_idle();
    CS_H();
}

__attribute__((unused))
static void fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    uint8_t hi = color >> 8, lo = color & 0xFF;

    set_window(x, y, x + w - 1, y + h - 1);
    DC_DAT();
    CS_L();
    for (uint32_t i = 0; i < (uint32_t)w * h; i++) {
        spi_tx(hi);
        spi_tx(lo);
    }
    spi_wait_idle();
    CS_H();
}

/* ---------------------------------------------------------------- 字模 */

#include "st7735_font64.h"      /* font64[N][512]，64x64，一字节 8 个像素 */

#define NCH      FONT64_N
#define TY       ((LAND_H - GLYPH) / 2)          /* 垂直居中，上下各留 8px */
#define STRIP_W  (NCH * GLYPH + GLYPH)           /* 末尾留一个字空隙 */

#define BG  0xFFFF      /* 底：白 */
/* 每个字一个颜色，白底上要够深才看得清 */
static const uint16_t char_color[NCH] = {
    0x0000,   /* 哈 黑 */
    0xC000,   /* ?  深红 */
    0x0010,   /* 你 深蓝 */
    0x0400,   /* 是 深绿 */
    0x8010,   /* 扎 紫 */
    0xC300,   /* 啤 深橙 */
    0x0000    /* 吧 黑 */
};

/* ---------------------------------------------------------------- 电池检测 */

/* 接线：电池正极 --10k--+--10k-- GND，中点接 PA0（ADC1_IN0），
 *       中点再挂 0.1uF 到 GND。中点电压是电池的一半，量程 1.85~2.1V，不会超 3.3V。
 *
 * 满电按 4.1V 算。带负载时电池端电压本来就低于空载的 4.2V，
 * 所以测到 4.1V 及以上一律当 100%，不会出现 105% 这种数。 */
#define BAT_FULL_MV   4100
#define BAT_EMPTY_MV  3300
#define BAT_PERIOD_MS 60000u

/* 本机校准：万用表实测 3.90V，本板读 3.792V，偏低 2.7%。
 * 这来自 VREF 实际值 + 两只 10k 的容差，是这块板自己的偏差，
 * 换一块板要重新标。用万用表量一次电池，填 BAT_CAL_NUM = 实测/读数*1000。 */
#define BAT_CAL_NUM 1029
#define BAT_CAL_DEN 1000
#define BAT_DEMO      0      /* 0 = 正式：PA0 实测电池；1 = 演示走一圈 */

#define ADC1_SR    (*(volatile uint32_t *)0x40012400)
#define ADC1_CR2   (*(volatile uint32_t *)0x40012408)
#define ADC1_SMPR2 (*(volatile uint32_t *)0x40012410)
#define ADC1_SQR1  (*(volatile uint32_t *)0x4001242C)
#define ADC1_SQR3  (*(volatile uint32_t *)0x40012434)
#define ADC1_DR    (*(volatile uint32_t *)0x4001244C)

static int g_pct = -1;                  /* 电池百分比；-1 = 还没测过，不画条 */

/* 电量条 8 段，彩虹色（白底上都压暗过，黄的太亮会看不见） */
#define SEG_N      8
#define SEG_W     (FB_H / SEG_N)        /* 每段 20 像素 */
static const uint16_t rainbow[SEG_N] = {
    0xC000,   /* 红 */
    0xC300,   /* 橙 */
    0x8400,   /* 暗黄 */
    0x0400,   /* 绿 */
    0x0410,   /* 青 */
    0x0010,   /* 蓝 */
    0x8010,   /* 紫 */
    0xC018    /* 洋红 */
};

__attribute__((unused))
static void bat_init(void)
{
    RCC_APB2ENR |= (1u << 9);                     /* ADC1 时钟 */

    /* APB2 是 64MHz，ADC 上限 14MHz，分频 /6 得 10.7MHz */
    RCC_CFGR = (RCC_CFGR & ~(3u << 14)) | (2u << 14);

    GPIOA_CRL &= ~0xFu;                           /* PA0 = 模拟输入 */

    ADC1_CR2 |= 1u;                               /* ADON */
    /* SWSTART 必须配合 EXTSEL=111（软件触发）和 EXTTRIG=1 才有效。
     * 默认 EXTSEL 是 000（TIM1_CC1），这时写 SWSTART 根本不启动转换，
     * 下面等 EOC 就会死等——表现正好是「屏不刷新」。 */
    ADC1_CR2 |= (7u << 17) | (1u << 20);
    delay_ms(2);

    ADC1_CR2 |= (1u << 3);                        /* RSTCAL 复位校准 */
    while (ADC1_CR2 & (1u << 3)) { }
    ADC1_CR2 |= (1u << 2);                        /* CAL 开始校准 */
    while (ADC1_CR2 & (1u << 2)) { }
}

static uint16_t bat_mv(void)
{
    /* 采样时间 239.5 周期。分压源阻抗 10k||10k = 5k，采短了读数会偏低 */
    ADC1_SMPR2 = 7u;
    ADC1_SQR1  = 0;                               /* 规则组只转 1 次 */
    ADC1_SQR3  = 0;                               /* 第 1 个转换 = 通道 0 (PA0) */

    ADC1_CR2 |= (1u << 22);                       /* SWSTART */

    /* 等 EOC，但必须有超时：没接电池、分压断线也不该把界面卡死 */
    uint32_t guard = 200000;
    while (!(ADC1_SR & (1u << 1))) {
        if (--guard == 0) return 0;               /* 超时就当 0V，界面照跑 */
    }
    uint32_t raw = ADC1_DR & 0xFFFu;

    /* 12bit / 3.3V 参考；中点电压乘 2 还原成电池电压，再乘校准系数 */
    uint32_t mv = (raw * 3300u * 2u) / 4095u;
    return (uint16_t)(mv * BAT_CAL_NUM / BAT_CAL_DEN);
}

static void set_pct(int pct)
{
    if (pct > 100) pct = 100;                     /* 4.1V 以上都算 100% */
    if (pct < 0)   pct = 0;

    g_pct = pct;
}

__attribute__((unused))
static void bat_update(void)
{
    int mv = bat_mv();
    set_pct((mv - BAT_EMPTY_MV) * 100 / (BAT_FULL_MV - BAT_EMPTY_MV));
}

/* ---------------------------------------------------------------- 绘制 */

/* 1bpp 帧缓存：80x160 只要 1600 字节，够在 20KB RAM 里放下。
 * 先在内存里把整帧拼好，再一次性推给屏——不再一边算一边发，
 * 边上就不会出现那种「自己吃自己」的竖杠。 */
#define FB_W  80
#define FB_H 160
static uint8_t fb[FB_H][FB_W / 8];
static uint16_t row_color[FB_H];   /* 每行用哪个颜色，整行同色，算一次就够 */
static uint16_t icon_row[FB_H];    /* 电量条每行的颜色，按段取彩虹色 */

/* RGB565 线性插值，f = 0..255，用来把 8 个锚点色揉成渐变 */
static uint16_t mix565(uint16_t a, uint16_t b, int f)
{
    int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    int r  = ar + (((br - ar) * f) >> 8);
    int g  = ag + (((bg - ag) * f) >> 8);
    int bl = ab + (((bb - ab) * f) >> 8);
    if (r < 0)  r = 0;
    if (r > 31) r = 31;
    if (g < 0)  g = 0;
    if (g > 63) g = 63;
    if (bl < 0)  bl = 0;
    if (bl > 31) bl = 31;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static void compose(uint16_t off)
{
    for (int py = 0; py < FB_H; py++) {
        uint8_t *row = fb[py];
        for (int i = 0; i < FB_W / 8; i++) row[i] = 0;

        int lx = (FB_H - 1 - py) + (int)off;      /* 从右往左滚 */
        lx %= STRIP_W;
        if (lx < 0) lx += STRIP_W;
        row_color[py] = BG;
        if (lx >= NCH * GLYPH) continue;          /* 字间空隙 */

        int ci = lx / GLYPH;                      /* 正向取字：哈 → 吧 */
        row_color[py] = char_color[ci];
        int cx = lx % GLYPH;
        const uint8_t *g = font64[ci];

        for (int cy = 0; cy < GLYPH; cy++) {
            if (g[cy * 8 + (cx >> 3)] & (0x80 >> (cx & 7))) {
                int px = TY + cy;                 /* 180° 后物理列 = 逻辑行 */
                row[px >> 3] |= (0x80 >> (px & 7));
            }
        }
    }

    /* 电量条：铺满整个宽度，上下各一条，无边框、无分段缝隙。
     * 颜色是把 8 个锚点色插值出来的连续渐变，看着是一整条彩虹。
     * 亮的长度按 8 档量化：每掉 12.5% 从右端缩一截。 */
    if (g_pct < 0) {
        for (int py = 0; py < FB_H; py++) icon_row[py] = BG;   /* 还没测，先不画 */
    } else {
        int lit    = (g_pct * SEG_N + 99) / 100;      /* 向上取整 */
        int lit_px = lit * FB_H / SEG_N;              /* 换算成像素长度 */

        for (int py = 0; py < FB_H; py++) {
            int d = FB_H - 1 - py;                     /* 距右端的距离 */

            if (d >= lit_px) {                         /* 右端先灭，向左边缩 */
                icon_row[py] = BG;
                continue;
            }

            /* 渐变也跟着镜像：d=0 在最右端，色点顺序一样，视觉上整条翻过来 */
            int x = d * (SEG_N - 1) * 256 / (FB_H - 1);
            int i = x >> 8;
            if (i > SEG_N - 2) i = SEG_N - 2;
            uint16_t c = mix565(rainbow[i], rainbow[i + 1], x & 0xFF);

            icon_row[py] = c;

            for (int ly = 0; ly < 8; ly++) {           /* 8px 铺满，不留白边 */
                int pt = ly;
                int pb = LAND_H - 8 + ly;
                fb[py][pt >> 3] |= (0x80 >> (pt & 7));
                fb[py][pb >> 3] |= (0x80 >> (pb & 7));
            }
        }
    }
}

static void blast(void)
{
    set_window(0, 0, W - 1, H - 1);
    DC_DAT();
    CS_L();

    for (int py = 0; py < FB_H; py++) {
        for (int i = 0; i < FB_W / 8; i++) {
            uint8_t b = fb[py][i];
            for (int k = 7; k >= 0; k--) {
                /* 字节 0（物理列 0..7）和字节 9（72..79）只有电量条会写 */
                uint16_t c = (b & (1u << k))
                             ? ((i == 0 || i == 9) ? icon_row[py] : row_color[py])
                             : BG;
                spi_tx(c >> 8);
                spi_tx(c & 0xFF);
            }
        }
    }
    spi_wait_idle();
    CS_H();
}

/* ---------------------------------------------------------------- 主程序 */

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* PC13 上那颗板载 LED，低电平亮 */
static void led_blink(int n)
{
    while (n--) {
        GPIOC_BSRR = (1u << (13 + 16));
        delay_ms(120);
        GPIOC_BSRR = (1u << 13);
        delay_ms(120);
    }
}

int main(void)
{
    clock_init();
    systick_init();

    /* 板载 LED（PC13，低电平亮）当心跳：明显闪就说明程序在跑，
     * 卡住不闪就是别的问题。 */
    RCC_APB2ENR |= (1u << 2) | (1u << 4);     /* GPIOA + GPIOC */
    gpio_mode(2, 13, 0x3);
    GPIOC_BSRR = (1u << 13);                  /* 先灭 */

    spi_init();

#if BL_ON_PIN
    pin_high(BL_PORT, BL_PIN);
#endif

    lcd_init();

#if BAT_DEMO
    /* 演示模式：不量电池，把百分比轮流走一遍，方便看电量条长什么样。
     * 正式用的时候把 BAT_DEMO 改成 0。 */
    static const uint8_t demo_steps[] = { 100, 85, 70, 55, 40, 25, 10, 0 };
#else
    bat_init();                         /* 只做初始化，第一次测量推迟到 5 秒后 */
#endif

    /* 底色开机刷一次，之后每帧整屏覆盖，不靠它清屏 */
    fill_ram(BG);
    led_blink(1);
    delay_ms(200);

    /* 上电瞬间有浪涌，电压会被拉低，这时候采到的数偏低。
     * 所以第一次测量推迟 5 秒，等电压稳住再读。 */
    __attribute__((unused)) uint32_t next_bat = 5000;

    for (;;) {
        for (uint16_t off = 0; off < STRIP_W; off += 2) {
            compose(off);
            blast();
            delay_ms(6);

#if BAT_DEMO
            set_pct(demo_steps[(g_ms / 2500) % 8]);   /* 每 2.5 秒换一档 */
#else
            if (g_ms >= next_bat) {
                next_bat = g_ms + BAT_PERIOD_MS;     /* 之后每 60 秒一次 */
                bat_update();                        /* 升了降了都直接反映 */
            }
#endif
        }
    }
}
