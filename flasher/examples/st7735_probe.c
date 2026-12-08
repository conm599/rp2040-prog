/* 0.96" 80x160 IPS 分阶段自检程序
 *
 * 目的：一次烧录，把「反色有没有生效」「坐标有没有对齐」两件事分别显示出来，
 *       不用来回来回改代码重烧。板载 LED（PC13，低电平亮）会在每一阶段开始前
 *       闪 N 下，用闪烁次数标明现在是第几阶段。
 *
 * 接线同 st7735_80x160.c：
 *   SCL -> PA5   SDA -> PA7   RES -> PA2   DC -> PA3   CS -> PA4
 *   BLK -> 见模块极性（有的接 GND 才亮）
 *
 * 三阶段循环：
 *   ① 闪 1 下 → INVON  + 纯红，停 3 秒
 *   ② 闪 2 下 → INVOFF + 纯红，停 3 秒
 *   ③ 闪 3 下 → 纯红底 + 3px 白色边框，停 4 秒
 *
 * 判断方法：
 *   ① 红 ② 青  → 反色命令有效，固定用 INVON
 *   ① 青 ② 青  → 芯片没理 0x21/0x20，驱动 IC 可能不是 ST7735
 *   ① 红 ② 红  → 反色保持不住，通常是初始化序列不对
 *   ③ 边框四边齐、贴住可视区 → X_OFF/Y_OFF 正确
 *   ③ 边框缺一边/偏移/撕裂   → 偏移或窗口设置不对（看缺口在哪边）
 */

#include <stdint.h>

/* ---------------------------------------------------------------- 引脚 */

#define SCK_PIN      5
#define MOSI_PIN     7
#define RES_PIN      2
#define DC_PIN       3
#define CS_PIN       4

#define X_OFF       26
#define Y_OFF        1
#define MADCTL_VAL  0xC0      /* 本自检固定用 0xC0（不交换行列） */

#define W  80
#define H 160

/* ---------------------------------------------------------------- 寄存器 */

#define RCC_APB2ENR (*(volatile uint32_t *)0x40021018)
#define RCC_CR      (*(volatile uint32_t *)0x40021000)
#define RCC_CFGR    (*(volatile uint32_t *)0x40021004)
#define FLASH_ACR   (*(volatile uint32_t *)0x40022000)

#define GPIOA_CRL   (*(volatile uint32_t *)0x40010800)
#define GPIOA_CRH   (*(volatile uint32_t *)0x40010804)
#define GPIOA_BSRR  (*(volatile uint32_t *)0x40010810)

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

static void clock_init(void)
{
    FLASH_ACR = (1u << 4) | 0x2;
    RCC_CFGR &= ~(0xFu << 18);
    RCC_CFGR |= (0xEu << 18);           /* ×16 */
    RCC_CFGR &= ~(1u << 16);            /* HSI/2 */
    RCC_CR |= (1u << 24);
    while (!(RCC_CR & (1u << 25))) { }
    RCC_CFGR = (RCC_CFGR & ~0x3u) | 0x2u;
    while (((RCC_CFGR >> 2) & 0x3u) != 0x2u) { }
    RCC_CFGR |= (1u << 10);
}

static void delay_ms(uint32_t ms)
{
    while (ms--) delay_loop(7000);
}

static void gpio_mode(int port, int pin, uint32_t cfg)
{
    volatile uint32_t *cr;
    if (port == 0)      cr = (pin < 8) ? &GPIOA_CRL : &GPIOA_CRH;
    else                cr = (pin < 8) ? &GPIOC_CRL : &GPIOC_CRH;

    uint32_t v = *cr;
    int shift = (pin & 7) * 4;
    v &= ~(0xFu << shift);
    v |= (cfg << shift);
    *cr = v;
}

#define PA_H(p)  (GPIOA_BSRR = (1u << (p)))
#define PA_L(p)  (GPIOA_BSRR = (1u << ((p) + 16)))
#define CS_L()   PA_L(CS_PIN)
#define CS_H()   PA_H(CS_PIN)
#define DC_CMD() PA_L(DC_PIN)
#define DC_DAT() PA_H(DC_PIN)
#define RES_L()  PA_L(RES_PIN)
#define RES_H()  PA_H(RES_PIN)

/* ---------------------------------------------------------------- SPI */

static void spi_init(void)
{
    gpio_mode(0, SCK_PIN,  0xB);
    gpio_mode(0, MOSI_PIN, 0xB);
    gpio_mode(0, RES_PIN,  0x3);
    gpio_mode(0, DC_PIN,   0x3);
    gpio_mode(0, CS_PIN,   0x3);

    RCC_APB2ENR |= (1u << 2) | (1u << 12);

    /* 主机 / 8bit / mode0 / /32 = 2MHz / 软件 NSS
     * 自检用低速，把信号完整性问题排除掉 */
    SPI1_CR1 = (1u << 9) | (1u << 8) | (1u << 2) | (1u << 6) | (4u << 3);
}

static inline void spi_tx(uint8_t b)
{
    while (!(SPI1_SR & SPI_SR_TXE)) { }
    *(volatile uint8_t *)&SPI1_DR = b;
}

static void spi_idle(void)
{
    while (SPI1_SR & SPI_SR_BSY) { }
}

/* ---------------------------------------------------------------- ST77xx */

static void wr_cmd(uint8_t c)
{
    DC_CMD(); CS_L(); spi_tx(c); spi_idle(); CS_H();
}

static void wr_data(uint8_t d)
{
    DC_DAT(); CS_L(); spi_tx(d); spi_idle(); CS_H();
}

static void wr_cmd_data(uint8_t c, const uint8_t *p, uint32_t n)
{
    wr_cmd(c);
    DC_DAT(); CS_L();
    for (uint32_t i = 0; i < n; i++) spi_tx(p[i]);
    spi_idle(); CS_H();
}

static void set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    uint8_t b[4];

    x0 += X_OFF; x1 += X_OFF;
    y0 += Y_OFF; y1 += Y_OFF;

    b[0] = x0 >> 8; b[1] = x0 & 0xFF; b[2] = x1 >> 8; b[3] = x1 & 0xFF;
    wr_cmd_data(0x2A, b, 4);
    b[0] = y0 >> 8; b[1] = y0 & 0xFF; b[2] = y1 >> 8; b[3] = y1 & 0xFF;
    wr_cmd_data(0x2B, b, 4);
    wr_cmd(0x2C);
}

static void lcd_init(void)
{
    static const uint8_t frmctr[]  = { 0x01, 0x2C, 0x2D };
    static const uint8_t frmctr3[] = { 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D };
    static const uint8_t pwctr1[]  = { 0xA2, 0x02, 0x84 };
    static const uint8_t pwctr3[]  = { 0x0A, 0x00 };
    static const uint8_t pwctr4[]  = { 0x8A, 0x2A };
    static const uint8_t pwctr5[]  = { 0x8A, 0xEE };
    static const uint8_t gmctrp1[] = { 0x02, 0x1c, 0x07, 0x12, 0x37, 0x32, 0x29,
                                       0x2d, 0x29, 0x25, 0x2b, 0x39, 0x00, 0x01, 0x03, 0x10 };
    static const uint8_t gmctrn1[] = { 0x03, 0x1d, 0x07, 0x06, 0x2e, 0x2c, 0x29,
                                       0x2d, 0x2e, 0x2e, 0x37, 0x3f, 0x00, 0x00, 0x02, 0x10 };

    RES_H(); delay_ms(5);
    RES_L(); delay_ms(20);
    RES_H(); delay_ms(120);

    wr_cmd(0x01); delay_ms(120);        /* SWRESET */
    wr_cmd(0x11); delay_ms(120);        /* SLPOUT */

    wr_cmd_data(0xB1, frmctr, 3);
    wr_cmd_data(0xB2, frmctr, 3);
    wr_cmd_data(0xB3, frmctr3, 6);
    wr_cmd(0xB4); wr_data(0x00);        /* INVCTR：用 0x00，不强制行反转 */

    wr_cmd_data(0xC0, pwctr1, 3);
    wr_cmd(0xC1); wr_data(0xC5);
    wr_cmd_data(0xC2, pwctr3, 2);
    wr_cmd_data(0xC3, pwctr4, 2);
    wr_cmd_data(0xC4, pwctr5, 2);
    wr_cmd(0xC5); wr_data(0x0E);

    wr_cmd(0x20);                       /* 先统一置 INVOFF，相位由阶段控制 */
    wr_cmd(0x36); wr_data(MADCTL_VAL);
    wr_cmd(0x3A); wr_data(0x05);        /* 16bit RGB565 */

    set_window(0, 0, W - 1, H - 1);

    wr_cmd_data(0xE0, gmctrp1, 16);
    wr_cmd_data(0xE1, gmctrn1, 16);

    wr_cmd(0x13); delay_ms(10);
    wr_cmd(0x29); delay_ms(100);
}

/* ---------------------------------------------------------------- 画图 */

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define RED    RGB565(255, 0, 0)
#define GREEN  RGB565(0, 255, 0)
#define BLUE   RGB565(0, 0, 255)
#define WHITE  RGB565(255, 255, 255)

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
    spi_idle();
    CS_H();
}

static void fill(uint16_t color)
{
    fill_rect(0, 0, W, H, color);
}

static void led_blink(int n)
{
    while (n--) {
        GPIOC_BSRR = (1u << (13 + 16));
        delay_ms(130);
        GPIOC_BSRR = (1u << 13);
        delay_ms(130);
    }
    delay_ms(250);
}

/* ---------------------------------------------------------------- 主程序 */

int main(void)
{
    clock_init();

    RCC_APB2ENR |= (1u << 2) | (1u << 4);
    gpio_mode(2, 13, 0x3);
    GPIOC_BSRR = (1u << 13);

    spi_init();
    lcd_init();

    for (;;) {
        /* ① 反色开 + 红 */
        led_blink(1);
        wr_cmd(0x21);
        fill(RED);
        delay_ms(3000);

        /* ② 反色关 + 红 */
        led_blink(2);
        wr_cmd(0x20);
        fill(RED);
        delay_ms(3000);

        /* ③ 白边框 + 红底，看对齐 */
        led_blink(3);
        wr_cmd(0x21);
        fill(RED);
        fill_rect(0,       0,       W, 3, WHITE);   /* 上 */
        fill_rect(0,       H - 3,   W, 3, WHITE);   /* 下 */
        fill_rect(0,       0,       3, H, WHITE);   /* 左 */
        fill_rect(W - 3,   0,       3, H, WHITE);   /* 右 */
        delay_ms(4000);
    }
}
