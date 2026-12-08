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
#define SCALE        4        /* 字模放大倍数：16 -> 64 像素高 */
#define GLYPH      (16 * SCALE)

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

static void delay_ms(uint32_t ms)
{
    while (ms--) delay_loop(7000);      /* 64MHz 下大约 1ms */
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
    wr_cmd(0x21);                       /* INVON */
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

/* 16x16 汉字点阵，每个字 32 字节：16 行 × 2 字节，高位在左。
 * 想换字：用 PCtoLCD2002 或 Image2LCD 按「阴码、逐行式、16x16」导出，
 * 粘贴到下面数组里，再把 CHARS / NCH 改掉即可。 */
#define NCH      8
#define STRIP_W (NCH * GLYPH + GLYPH)    /* 末尾留一个字的空隙，滚起来不粘连 */

static const uint8_t zh_font[NCH][32] = {
    { 0x00,0x00, 0x00,0x60, 0x00,0x60, 0x3C,0x70, 0x2C,0xD8, 0x2C,0x8C, 0x2D,0x8E, 0x2F,0xFA,
      0x2C,0x00, 0x2C,0xFC, 0x3C,0xFC, 0x2C,0x8C, 0x20,0x8C, 0x20,0xFC, 0x00,0x8C, 0x00,0x80 },  /* 哈 */
    { 0x00,0x00, 0x00,0x00, 0x0C,0x00, 0x1E,0x00, 0x33,0x00, 0x13,0x00, 0x02,0x00, 0x06,0x00,
      0x04,0x00, 0x0C,0x00, 0x08,0x00, 0x00,0x00, 0x0C,0x00, 0x0C,0x00, 0x00,0x00, 0x00,0x00 },  /* ？ */
    { 0x00,0x00, 0x08,0x80, 0x19,0x80, 0x11,0xFC, 0x33,0xFE, 0x32,0x04, 0x76,0x64, 0x50,0x60,
      0x11,0x68, 0x11,0x6C, 0x13,0x64, 0x16,0x66, 0x14,0x62, 0x10,0x60, 0x10,0xE0, 0x10,0x80 },  /* 你 */
    { 0x00,0x00, 0x1F,0xF8, 0x18,0x18, 0x1F,0xF8, 0x18,0x18, 0x1F,0xF8, 0x00,0x00, 0x7F,0xFE,
      0x01,0x80, 0x09,0x80, 0x19,0xFC, 0x1D,0x80, 0x37,0x80, 0x61,0xFE, 0x00,0x00, 0x00,0x00 },  /* 是 */
    { 0x00,0x00, 0x00,0x00, 0x0C,0x00, 0x1E,0x00, 0x33,0x00, 0x13,0x00, 0x02,0x00, 0x06,0x00,
      0x04,0x00, 0x0C,0x00, 0x08,0x00, 0x00,0x00, 0x0C,0x00, 0x0C,0x00, 0x00,0x00, 0x00,0x00 },  /* ？ */
    { 0x00,0x00, 0x08,0x60, 0x08,0x60, 0x7E,0x60, 0x7E,0x60, 0x08,0x60, 0x0A,0x60, 0x0E,0x60,
      0x78,0x60, 0x68,0x60, 0x08,0x60, 0x08,0x62, 0x08,0x62, 0x38,0x7E, 0x00,0x00, 0x00,0x00 },  /* 扎 */
    { 0x00,0x00, 0x00,0x60, 0x01,0xFC, 0x7B,0xFC, 0x49,0x24, 0x49,0xFC, 0x49,0x64, 0x49,0x64,
      0x4B,0xFC, 0x68,0xD8, 0x78,0xD0, 0x4B,0xFE, 0x43,0xFE, 0x00,0x10, 0x00,0x10, 0x00,0x10 }, /* 啤 */
    { 0x00,0x00, 0x01,0xFC, 0x79,0x24, 0x69,0x24, 0x69,0x24, 0x69,0x24, 0x69,0x24, 0x69,0xFC,
      0x69,0x04, 0x79,0x00, 0x69,0x00, 0x61,0x02, 0x01,0x02, 0x01,0xFE, 0x00,0x00, 0x00,0x00 }, /* 吧 */
};

/* 每个字一个颜色，看起来热闹点 */
/* 白底，字用深色，小屏上反差够 */
#define BG  0xFFFF
static const uint16_t char_color[NCH] = {
    0x0000, 0xF800, 0x0010, 0x0400, 0x8010, 0xFC00, 0x0000, 0xF800
};

/* ---------------------------------------------------------------- 滚动 */

/* 逻辑画面 160x80（横），物理面板竖屏 80x160。
 * 不带 180° 时：物理列 px = LAND_H-1-ly，物理行 py = lx。
 * 带 180° 时整个画面再翻一次：px = ly，py = LAND_W-1-lx。
 *
 * 这里每帧重画整个可视区（80x160），字带之外一律刷白底。
 * 只画字带那一窄条的话，边界上会留一列没被刷到，看着像一条青色扫描杠。 */
#define TY ((LAND_H - GLYPH) / 2)

static void draw_strip(uint16_t off)
{
    set_window(0, 0, W - 1, H - 1);
    DC_DAT();
    CS_L();

    for (int py = 0; py < H; py++) {
#if FLIP180
        int lx = (int)(H - 1 - py) - (int)off;     /* 从右往左送 = 视觉上从左往右滚 */
#else
        int lx = py + (int)off;
#endif
        lx %= STRIP_W;
        if (lx < 0) lx += STRIP_W;

        for (int px = 0; px < W; px++) {
#if FLIP180
            int ly = px;
#else
            int ly = LAND_H - 1 - px;
#endif
            uint16_t color = BG;

            if (ly >= TY && ly < TY + GLYPH && lx < NCH * GLYPH) {
                /* 采样方向反转后，字序也跟着倒过来了，这里再倒回去，
                 * 保证先出来的是第一个字（哈）而不是最后一个 */
                int ci  = NCH - 1 - (lx / GLYPH);
                int bit = (lx % GLYPH) / SCALE;
                int row = (ly - TY) / SCALE;
                uint16_t rowbits = ((uint16_t)zh_font[ci][row * 2] << 8) | zh_font[ci][row * 2 + 1];
                if (rowbits & (0x8000u >> bit))
                    color = char_color[ci];
            }
            spi_tx(color >> 8);
            spi_tx(color & 0xFF);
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

    /* 底色只在开机刷一次。放进循环里的话，每滚完一轮都会整屏黑一下，
     * 就是那种「最后一个字要接上时闪一下」。 */
    fill_ram(BG);
    led_blink(1);
    delay_ms(200);

    for (;;) {
        /* off 到 STRIP_W 正好等于滚过一整圈，取模后无缝接上，中间不刷底色 */
        for (uint16_t off = 0; off < STRIP_W; off += 2) {
            draw_strip(off);
            delay_ms(20);                       /* 一帧约 10ms 送数据 + 20ms 停顿 */
        }
    }
}
