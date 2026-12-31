#include "bk4819.h"
#include "../misc.h"
#include "at32f423.h"
#include "bk4819-regs.h"
#include "board.h"
#include "../helper/settings.h"

#define PIN_SET(port, pin) ((port)->scr = (pin))
#define PIN_CLR(port, pin) ((port)->clr = (pin))
#define PIN_GET(port, pin) ((port)->idt & (pin))

/* BK4819 #1: SCN PA8, SDA PC9, SCK PF6 */
#define BK1_SCN_PIN GPIO_PINS_8
#define BK1_SCN_PORT GPIOA
#define BK1_SDA_PIN GPIO_PINS_9
#define BK1_SDA_PORT GPIOC
#define BK1_SCK_PIN GPIO_PINS_6
#define BK1_SCK_PORT GPIOF

/* BK4819 #2: SCN PC7, SDA PC6, SCK PC8 */
#define BK2_SCN_PIN GPIO_PINS_7
#define BK2_SCN_PORT GPIOC
#define BK2_SDA_PIN GPIO_PINS_6
#define BK2_SDA_PORT GPIOC
#define BK2_SCK_PIN GPIO_PINS_8
#define BK2_SCK_PORT GPIOC

static const BK4819_AF_Type_t MOD_TYPE_REG47_VALUES[] = {
    [MOD_FM] = BK4819_AF_FM,      [MOD_AM] = BK4819_AF_FM,
    [MOD_LSB] = BK4819_AF_USB,    [MOD_USB] = BK4819_AF_USB,
    [MOD_BYP] = BK4819_AF_BYPASS, [MOD_RAW] = BK4819_AF_RAW,
    [MOD_WFM] = BK4819_AF_FM,
};

/* AF DAC Gain (REG_48 <3:0>): 0..15, ~2 дБ/шаг. Было 8; 2 = -12 дБ,
 * чтобы даже минимальная громкость не была чрезмерной. */
#define BK4819_AF_DAC_GAIN 2u

typedef struct {
  gpio_type *scn_port;
  uint16_t scn_pin;
  gpio_type *sda_port;
  uint16_t sda_pin;
  gpio_type *sck_port;
  uint16_t sck_pin;
  uint16_t gpioOutState;
  uint8_t selectedFilter;
  uint32_t freqCacheLow;
  uint32_t freqCacheHigh;
  ModulationType lastModulation;
  bool reg30_cached;
  uint16_t reg30_cache;
} BK4819_Chip;

static BK4819_Chip g_chips[2] = {
    [0] =
        {
            .scn_port = nullptr,
            .scn_pin = 0,
            .sda_port = nullptr,
            .sda_pin = 0,
            .sck_port = nullptr,
            .sck_pin = 0,
            .gpioOutState = 0x0,
            .selectedFilter = 255,
            .freqCacheLow = 0,
            .freqCacheHigh = 0,
            .lastModulation = MOD_WFM,
            .reg30_cached = false,
            .reg30_cache = 0,
        },
    [1] =
        {
            .scn_port = nullptr,
            .scn_pin = 0,
            .sda_port = nullptr,
            .sda_pin = 0,
            .sck_port = nullptr,
            .sck_pin = 0,
            .gpioOutState = 0x0,
            .selectedFilter = 255,
            .freqCacheLow = 0,
            .freqCacheHigh = 0,
            .lastModulation = MOD_WFM,
            .reg30_cached = false,
            .reg30_cache = 0,
        },
};

static BK4819_Chip *g_bk = &g_chips[0];

// Период полутакта SPI. Даташит: SCK до 8 МГц, высокий/низкий >=25 нс;
// запас 150 нс на 150 МГц. На 150 МГц 1 мкс на бит давал ~72 мкс на запись
// регистра, и перестройка со сбросом REG_30 стоила ~300 мкс — это половина
// времени скана при короткой выдержке.
#define BK_SPI_HALF_PERIOD_NS 150u

// Пауза между спадом SCK и выборкой SDA при ЧТЕНИИ. BK выдаёт бит после
// спада, но на этой плате линия SDA поднимается медленно: при 1.5 мкс/бит
// чтение уже мусор, при 2.0 — верно. 2.5 мкс — запас.
#define BK_SPI_READ_SAMPLE_NS 2500u

// tNXT из даташита: от спада SCK (конец адреса) до следующего подъёма >=1 мкс.
#define BK_SPI_ADDR_GAP_NS 1000u

static inline uint32_t bk_ns_to_cycles(uint32_t ns) {
  uint32_t cycles = (SystemCoreClock / 1000000UL * ns) / 1000u;
  return cycles ? cycles : 1; // минимум 1 цикл
}

static uint32_t s_bkHalfCycles = bk_ns_to_cycles(BK_SPI_HALF_PERIOD_NS);
static uint32_t s_bkReadCycles = bk_ns_to_cycles(BK_SPI_READ_SAMPLE_NS);
static uint32_t s_bkAddrGapCycles = bk_ns_to_cycles(BK_SPI_ADDR_GAP_NS);

static inline void bk_delay_cycles(uint32_t cycles) {
  uint32_t start = DWT->CYCCNT;
  while ((DWT->CYCCNT - start) < cycles)
    ;
}

static inline void bk_delay(void) { bk_delay_cycles(s_bkHalfCycles); }

static void gpio_set_output(gpio_type *port, uint16_t pin) {
  gpio_init_type g;
  gpio_default_para_init(&g);
  g.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
  g.gpio_out_type = GPIO_OUTPUT_PUSH_PULL;
  g.gpio_mode = GPIO_MODE_OUTPUT;
  g.gpio_pins = pin;
  g.gpio_pull = GPIO_PULL_NONE;
  gpio_init(port, &g);
}
static inline void sda_input(void) {
  // mode = 00 (input)
  g_bk->sda_port->cfgr &= ~(3u << (__builtin_ctz(g_bk->sda_pin) * 2));
}

static inline void sda_output(void) {
  uint8_t shift = __builtin_ctz(g_bk->sda_pin) * 2;
  uint32_t cfgr = g_bk->sda_port->cfgr;
  cfgr = (cfgr & ~(3u << shift)) | (1u << shift); // mode = 01 (output)
  g_bk->sda_port->cfgr = cfgr;
}

void BK4819_SelectChip(uint8_t chip) {
  crm_periph_clock_enable(CRM_GPIOA_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOC_PERIPH_CLOCK, TRUE);
  crm_periph_clock_enable(CRM_GPIOF_PERIPH_CLOCK, TRUE);

  g_bk = &g_chips[chip ? 1 : 0];

  if (chip == 0) {
    g_bk->scn_port = BK1_SCN_PORT;
    g_bk->scn_pin = BK1_SCN_PIN;
    g_bk->sda_port = BK1_SDA_PORT;
    g_bk->sda_pin = BK1_SDA_PIN;
    g_bk->sck_port = BK1_SCK_PORT;
    g_bk->sck_pin = BK1_SCK_PIN;
  } else {
    g_bk->scn_port = BK2_SCN_PORT;
    g_bk->scn_pin = BK2_SCN_PIN;
    g_bk->sda_port = BK2_SDA_PORT;
    g_bk->sda_pin = BK2_SDA_PIN;
    g_bk->sck_port = BK2_SCK_PORT;
    g_bk->sck_pin = BK2_SCK_PIN;
  }

  /* reg30_cached НЕ сбрасываем: кэш — на чип, все записи идут через
   * WriteRegister; иначе каждый TuneTo делал чтение по шине (медленно и
   * при сбое чтения портил REG_30). Сброс — только в BK4819_Init. */

  gpio_set_output(g_bk->scn_port, g_bk->scn_pin);
  gpio_set_output(g_bk->sda_port, g_bk->sda_pin);
  gpio_set_output(g_bk->sck_port, g_bk->sck_pin);

  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  PIN_SET(g_bk->sda_port, g_bk->sda_pin);
}

static void write_u16(uint16_t data) {
  gpio_type *sda_port = g_bk->sda_port;
  uint16_t sda_pin = g_bk->sda_pin;
  gpio_type *sck_port = g_bk->sck_port;
  uint16_t sck_pin = g_bk->sck_pin;

  for (int i = 0; i < 16; i++) {
    if (data & 0x8000)
      PIN_SET(sda_port, sda_pin);
    else
      PIN_CLR(sda_port, sda_pin);
    bk_delay();
    PIN_CLR(sck_port, sck_pin);
    bk_delay();
    PIN_SET(sck_port, sck_pin);
    bk_delay();
    data <<= 1;
  }
}

static void write_u8(uint8_t data) {
  gpio_type *sda_port = g_bk->sda_port;
  uint16_t sda_pin = g_bk->sda_pin;
  gpio_type *sck_port = g_bk->sck_port;
  uint16_t sck_pin = g_bk->sck_pin;

  for (int i = 0; i < 8; i++) {
    if (data & 0x80)
      PIN_SET(sda_port, sda_pin);
    else
      PIN_CLR(sda_port, sda_pin);
    bk_delay();
    PIN_CLR(sck_port, sck_pin);
    bk_delay();
    PIN_SET(sck_port, sck_pin);
    bk_delay();
    data <<= 1;
  }
}

static uint16_t read_u16(void) {
  sda_input();
  gpio_type *sda_port = g_bk->sda_port;
  uint16_t sda_pin = g_bk->sda_pin;
  gpio_type *sck_port = g_bk->sck_port;
  uint16_t sck_pin = g_bk->sck_pin;

  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    PIN_SET(sck_port, sck_pin);
    bk_delay();
    PIN_CLR(sck_port, sck_pin);
    bk_delay_cycles(s_bkReadCycles); /* данные BK после спада SCK */
    v <<= 1;
    if (PIN_GET(sda_port, sda_pin))
      v |= 1;
  }
  sda_output();
  return v;
}

static inline void regcache_write(uint8_t reg, uint16_t data) {
  switch (reg) {
  case BK4819_REG_30:
    g_bk->reg30_cache = data;
    g_bk->reg30_cached = true;
    return;
  default:
    return;
  }
}

static inline uint16_t regcache_read(uint8_t reg) {
  switch (reg) {
  case BK4819_REG_30:
    return g_bk->reg30_cached ? g_bk->reg30_cache : 0xFFFF;
  default:
    return 0xFFFF;
  }
}

void BK4819_WriteRegister(uint8_t reg, uint16_t data) {
  regcache_write(reg, data);

  uint32_t primask = __get_PRIMASK();
  __disable_irq();

  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  bk_delay();
  PIN_CLR(g_bk->scn_port, g_bk->scn_pin);
  write_u8(reg);
  write_u16(data);
  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  bk_delay();
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  PIN_SET(g_bk->sda_port, g_bk->sda_pin);

  __set_PRIMASK(primask);
}

static uint16_t read_raw(uint8_t reg);

uint16_t BK4819_ReadRegister(uint8_t reg) {
  uint16_t cached = regcache_read(reg);
  if (cached != 0xFFFF)
    return cached;
  return read_raw(reg);
}

uint16_t BK4819_ReadRegisterRaw(uint8_t reg) { return read_raw(reg); }

static uint16_t read_raw(uint8_t reg) {
  uint32_t primask = __get_PRIMASK();
  __disable_irq();

  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  bk_delay();
  PIN_CLR(g_bk->scn_port, g_bk->scn_pin);
  write_u8(reg | 0x80);
  bk_delay_cycles(s_bkAddrGapCycles); /* tNXT: адрес -> данные */
  uint16_t v = read_u16();
  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  bk_delay();
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  PIN_SET(g_bk->sda_port, g_bk->sda_pin);

  __set_PRIMASK(primask);
  return v;
}

static const uint8_t sqTypeValues[4] = {0x88, 0xAA, 0xCC, 0xFF};
static const uint8_t DTMF_COEFFS[] = {111, 107, 103, 98, 80,  71,  58,  44,
                                      65,  55,  37,  23, 228, 203, 181, 159};

const Gain GAIN_TABLE[32] = {
    {0x3ff, 0},  // AUTO
    {0x3ff, 0},  //
    {0x3f7, 3},  //
    {0x3ef, 6},  //
    {0x3e7, 8},  //
    {0x3e6, 11}, //
    {0x3e5, 14}, //
    {0x3e4, 17}, //
    {0x3d3, 20}, //
    {0x3b3, 22}, //
    {0x3c3, 25}, //
    {0x3b2, 28}, //
    {0x3c2, 31}, //
    {0x3b1, 34}, //
    {0x3f0, 36}, //
    {0x3e8, 39}, //
    {0x390, 42}, //
    {0x3a0, 45}, //
    {0x368, 48}, //
    {0x360, 50}, //
    {0x348, 53}, //
    {0x2a0, 56}, //
    {0x301, 59}, //
    {0x20a, 62}, //
    {0x248, 64}, //
    {0x10a, 67}, //
    {0x201, 70}, //
    {0x109, 73}, //
    {0x200, 76}, //
    {0x1, 78},   //
    {0x100, 81}, //
    {0x0, 84},   //

};

static inline uint16_t scale_freq(const uint16_t freq) {
  return ((uint32_t)freq * 1353245u + (1u << 16)) >> 17;
}

void BK4819_Idle(void) { BK4819_WriteRegister(BK4819_REG_30, 0x0000); }

/* ── RX suspend на время кадра дисплея ──────────────────────── */
/* Снимаем только приёмный тракт, PLL/VCO и частота остаются: после кадра
 * достаточно вернуть регистр и дать АРУ/RSSI пару миллисекунд. */
static uint16_t s_rxSaved;
static bool s_rxSuspendValid;

static const uint16_t RX_TRACK_MASK =
    BK4819_REG_30_ENABLE_VCO_CALIB | BK4819_REG_30_ENABLE_PLL_VCO |
    BK4819_REG_30_ENABLE_RX_LINK | BK4819_REG_30_ENABLE_AF_DAC |
    BK4819_REG_30_ENABLE_DISC_MODE | BK4819_REG_30_ENABLE_RX_DSP;

void BK4819_RxSuspend(void) {
  if (s_rxSuspendValid)
    return;
  uint16_t reg = BK4819_ReadRegisterRaw(BK4819_REG_30);
  if (reg == 0xFFFF) /* шина не ответила — не трогаем чип */
    return;
  s_rxSaved = reg;
  s_rxSuspendValid = true;
  BK4819_WriteRegister(BK4819_REG_30, (uint16_t)(reg & ~RX_TRACK_MASK));
}

void BK4819_RxResume(void) {
  if (!s_rxSuspendValid)
    return;
  s_rxSuspendValid = false;
  /* Возвращаем тракт и заново запускаем калибровку VCO: кадр мог прервать
   * калибровку, начатую последним TuneTo, иначе приём остаётся обесцененным
   * до следующей перестройки (в «still» её может не быть). */
  BK4819_WriteRegister(BK4819_REG_30,
                       (uint16_t)(s_rxSaved & ~BK4819_REG_30_ENABLE_VCO_CALIB));
  BK4819_WriteRegister(BK4819_REG_30, s_rxSaved);
  delay_us(1500);
}

/* ── Filter band tracking ───────────────────────────────────── */

typedef enum {
  BAND_HF = 0,
  BAND_VHF,
  BAND_UHF,
  BAND_800,
  BAND_UNSET,
} BandState_t;

static BandState_t lastBand = BAND_UNSET;

static BandState_t getBand(uint32_t f) {
  if (f >= 800 * MHZ)
    return BAND_800;
  if (f >= (uint32_t)(Settings_Get(SET_BOUND240_280) ? 280 : 240) * MHZ)
    return BAND_UHF;
  if (f >= 30 * MHZ)
    return BAND_VHF;
  return BAND_HF;
}

/* ── AF response (EQ) ───────────────────────────────────────────
 * Таблицы из k1-fw BK4819_SetAFResponse: индекс gain_db+4 (0 = -4 дБ,
 * 4 = 0 дБ, 8 = +4 дБ). 3 кГц — одно слово, 300 Гц — две таблицы. */
static const uint16_t AF_3K[9] = {
    0xDA00, 0xE800, 0xF200, 0xFA02, 0xF50B, 0xE61C, 0xDF22, 0xD42D, 0xCC35,
};
static const uint16_t AF_300_D1[9] = {
    0x94A9, 0x935A, 0x920B, 0x91C1, 0x9009, 0x8F90, 0x8F46, 0x8ED8, 0x8D8F,
};
static const uint16_t AF_300_D2[9] = {
    0x2EEE, 0x2EFF, 0x3010, 0x3040, 0x31A9, 0x31F3, 0x31E7, 0x3232, 0x3359,
};

static uint8_t afGainIndex(Setting s) {
  int32_t v = Settings_Get(s);
  if (v < 0)
    v = 0;
  if (v > 8)
    v = 8;
  return (uint8_t)v;
}

void BK4819_ApplyAFResponseRX(bool ssb) {
  uint8_t i = afGainIndex(SET_AF_RX_300);
  BK4819_WriteRegister(0x54, AF_300_D1[i]);
  BK4819_WriteRegister(0x55, AF_300_D2[i]);
  /* SSB пишет своё слово в REG_75 в SetModulation — 3 кГц не трогаем. */
  if (!ssb) {
    i = afGainIndex(SET_AF_RX_3K);
    BK4819_WriteRegister(0x75, AF_3K[i]);
  }
}

void BK4819_ApplyAFResponseTX(void) {
  uint8_t i = afGainIndex(SET_AF_TX_300);
  BK4819_WriteRegister(0x44, AF_300_D1[i]);
  BK4819_WriteRegister(0x45, AF_300_D2[i]);
  /* 0 дБ (индекс 4) оставляет заводское слово REG_74 из калибровки tx3k. */
  i = afGainIndex(SET_AF_TX_3K);
  if (i != 4)
    BK4819_WriteRegister(0x74, AF_3K[i]);
}

void BK4819_Init(void) {
  /* Пересчитать тайминги здесь: статические инициализаторы выполняются до
   * настройки 150 МГц, и s_*Cycles на старте могли быть нулевыми — тогда
   * SPI писал/читал мусор, BK «немел» до первой ручной команды. */
  s_bkHalfCycles = bk_ns_to_cycles(BK_SPI_HALF_PERIOD_NS);
  s_bkReadCycles = bk_ns_to_cycles(BK_SPI_READ_SAMPLE_NS);
  s_bkAddrGapCycles = bk_ns_to_cycles(BK_SPI_ADDR_GAP_NS);
  g_bk->reg30_cached = false;
  /* После переинициализации/сброса чипа кэш частоты и модуляции больше не
   * соответствует железу — следующий тюн обязан записать их заново. */
  g_bk->freqCacheLow = 0xFFFFFFFFu;
  g_bk->freqCacheHigh = 0xFFFFFFFFu;
  g_bk->lastModulation = (ModulationType)0xFF;
  lastBand = BAND_UNSET; // REG_33 сейчас будет обнулён, кэш должен совпадать

  PIN_SET(g_bk->scn_port, g_bk->scn_pin);
  PIN_SET(g_bk->sck_port, g_bk->sck_pin);
  PIN_SET(g_bk->sda_port, g_bk->sda_pin);

  /* Soft reset (REG_00=1) не используем: с быстрым SPI он иногда оставлял
   * чип без ID (REG_00=0) и с залипшим PLL. После включения питания у BK
   * значения по умолчанию, а всё нужное ниже перезаписывается. */
  BK4819_WriteRegister(BK4819_REG_37, 0x1D0F);

  g_bk->gpioOutState = 0;
  lastBand = BAND_UNSET;
  BK4819_WriteRegister(BK4819_REG_33, g_bk->gpioOutState);

  BK4819_SetupPowerAmplifier(0, 0);

  BK4819_WriteRegister(0x1E, 0x4c58);
  BK4819_WriteRegister(BK4819_REG_1F, 0x5454);

  BK4819_SetAGC(true, 0);

  BK4819_WriteRegister(BK4819_REG_3F, 0);
  BK4819_WriteRegister(BK4819_REG_3E, 0xA037);

  for (uint8_t i = 0; i < 16; i++)
    BK4819_WriteRegister(0x09, (i << 12) | DTMF_COEFFS[i]);

  BK4819_WriteRegister(BK4819_REG_48,
                       (11u << 12) | (0 << 10) | (58 << 4) |
                           (BK4819_AF_DAC_GAIN << 0));

  BK4819_WriteRegister(BK4819_REG_19, 0x1041);
  BK4819_WriteRegister(BK4819_REG_7D, 0xE940 | 10); // mic
  BK4819_WriteRegister(0x74, 0xAF1F);

  BK4819_WriteRegister(BK4819_REG_24, 0);

  BK4819_SetDeviation(50 * 10);
  BK4819_ApplyAFResponseRX(false);
}

int8_t BK4819_GetAgcIndex() {
  int8_t idx = (BK4819_ReadRegister(BK4819_REG_7E) >> 12) & 7;
  if (idx > 3) {
    idx -= 8;
  }
  return idx;
}

void BK4819_DisableDTMF(void);
static inline uint16_t _ReadRegCached(uint8_t reg) {
  return regcache_read(reg);
}

uint8_t BK4819_GetAttenuation() {
  uint8_t reg = BK4819_REG_13;
  switch (BK4819_GetAgcIndex()) {
  case 0:
    reg = BK4819_REG_10;
    break;
  case 1:
    reg = BK4819_REG_11;
    break;
  case 2:
    reg = BK4819_REG_12;
    break;
  case 3:
    reg = BK4819_REG_13;
    break;
  case -1:
    reg = BK4819_REG_14;
    break;
  }
  static const uint8_t lna_peak[4] = {19, 16, 11, 0};
  static const uint8_t lna_gain[8] = {24, 19, 14, 9, 6, 4, 2, 0};
  static const uint8_t mixer_gain[4] = {8, 6, 3, 0};
  static const uint8_t pga_gain[8] = {33, 27, 21, 15, 9, 6, 3, 0};

  uint16_t v = BK4819_ReadRegister(reg);
  return lna_peak[(v >> 8) & 3] + lna_gain[(v >> 5) & 7] +
         mixer_gain[(v >> 3) & 3] + pga_gain[v & 7];
}

typedef struct {
  uint8_t lo;
  uint8_t low;
  uint8_t high;
} AgcConfig;

static const AgcConfig AGC_DEFAULT = {0, 56, 84};
static const AgcConfig AGC_FAST = {0, 32, 50};

void BK4819_SetAGC(bool fm, uint8_t gainIndex) {
  const bool enableAgc = gainIndex == AUTO_GAIN_INDEX;
  const AgcConfig *cfg = fm ? &AGC_DEFAULT : &AGC_FAST;
  uint16_t reg13 = enableAgc ? 0x03DF : GAIN_TABLE[gainIndex].regValue;
  uint16_t reg14 = fm ? 0x0210 : 0x0000;
  uint16_t reg49 =
      fm ? 0x2AB2 : (cfg->lo << 14) | (cfg->high << 7) | (cfg->low << 0);

  uint16_t reg7E = BK4819_ReadRegister(BK4819_REG_7E);
  reg7E &= ~((1 << 15) | (0b111 << 12)); // Clear AGC and index bits
  reg7E |= (!enableAgc << 15) |          // AGC fix mode
           (3u << 12) |                  // AGC fix index
           (5u << 3) |                   // Default DC
           (6u << 0);                    // Default value

  BK4819_WriteRegister(BK4819_REG_13, reg13);
  BK4819_WriteRegister(BK4819_REG_14, reg14);

  BK4819_WriteRegister(BK4819_REG_49, reg49);
  BK4819_WriteRegister(BK4819_REG_7E, reg7E);
}

uint8_t BK4819_GetGainDb(uint8_t gainIndex) {
  return gainIndex < 32 ? GAIN_TABLE[gainIndex].gainDb : 0;
}

void BK4819_SetAFC(uint8_t level) {
  if (level > 8) {
    level = 8;
  }

  if (level) {
    BK4819_WriteRegister(0x73, (8 - level) << 11);
  } else {
    BK4819_WriteRegister(0x73, BK4819_ReadRegister(0x73) | (1 << 4));
  }
}

uint8_t BK4819_GetAFC() {
  uint16_t afc = BK4819_ReadRegister(0x73);
  if (((afc >> 4) & 1) == 0) {
    return 8 - ((afc >> 11) & 0b111);
  }
  return 0;
}

/* Знаковая поправка AFC из REG_6D: как BK4819_GetAFCValue в k1-fw. */
int16_t BK4819_GetAFCValue() {
  return ((int16_t)BK4819_ReadRegister(0x6D) * 5) / 6;
}

uint32_t BK4819_GetFrequency(void) {
  return (BK4819_ReadRegister(BK4819_REG_39) << 16) |
         BK4819_ReadRegister(BK4819_REG_38);
}

static void BK4819_SetFrequency(uint32_t freq) {
  uint16_t low = freq & 0xFFFF;
  uint16_t high = (freq >> 16) & 0xFFFF;

  if (low != g_bk->freqCacheLow) {
    BK4819_WriteRegister(BK4819_REG_38, low);
    g_bk->freqCacheLow = low;
  }

  if (high != g_bk->freqCacheHigh) {
    BK4819_WriteRegister(BK4819_REG_39, high);
    g_bk->freqCacheHigh = high;
  }
}

void BK4819_TuneTo(uint32_t freq, bool precise) {
  /* Частота 0/вне диапазона: импульс VCO_CALIB на нуле вешает PLL
   * (REG_30 залипает в 0x0430 до снятия питания). Не трогаем чип. */
  if (freq < BK4819_F_MIN || freq > BK4819_F_MAX)
    return;
  BK4819_SetFrequency(freq);

  uint16_t reg = BK4819_ReadRegister(BK4819_REG_30);
  if (precise) {
    BK4819_WriteRegister(BK4819_REG_30, 0x0200);
  } else {
    BK4819_WriteRegister(BK4819_REG_30, reg & ~BK4819_REG_30_ENABLE_VCO_CALIB);
  }
  BK4819_WriteRegister(BK4819_REG_30, reg);
}

void BK4819_RX_TurnOn(void) {
  BK4819_WriteRegister(BK4819_REG_36, 0x0000);
  BK4819_WriteRegister(BK4819_REG_37, 0x1F0F);
  /* Включать VCO-калибровку при нулевых REG_38/39 нельзя: PLL залипает
   * в REG_30=0x0430. Даём валидную опору до импульса. */
  g_bk->freqCacheLow = 0xFFFFFFFFu;
  g_bk->freqCacheHigh = 0xFFFFFFFFu;
  BK4819_SetFrequency(14550000);
  delay_us(1000);
  BK4819_WriteRegister(BK4819_REG_30, 0x0200);

  BK4819_WriteRegister(
      BK4819_REG_30,
      BK4819_REG_30_ENABLE_VCO_CALIB | BK4819_REG_30_DISABLE_UNKNOWN |
          BK4819_REG_30_ENABLE_RX_LINK | BK4819_REG_30_ENABLE_AF_DAC |
          BK4819_REG_30_ENABLE_DISC_MODE | BK4819_REG_30_ENABLE_PLL_VCO |
          BK4819_REG_30_DISABLE_PA_GAIN | BK4819_REG_30_DISABLE_MIC_ADC |
          BK4819_REG_30_DISABLE_TX_DSP | BK4819_REG_30_ENABLE_RX_DSP);
  /* Дать VCO-калибровке завершиться до следующей перестройки. */
  delay_us(1500);
}

void BK4819_RxEnable(void) {
  BK4819_WriteRegister(BK4819_REG_36, 0x0000);
  BK4819_WriteRegister(BK4819_REG_37, 0x1F0F);
  BK4819_WriteRegister(BK4819_REG_30, 0x0200);
  delay_us(1500);
  BK4819_WriteRegister(
      BK4819_REG_30,
      BK4819_REG_30_ENABLE_VCO_CALIB | BK4819_REG_30_DISABLE_UNKNOWN |
          BK4819_REG_30_ENABLE_RX_LINK | BK4819_REG_30_ENABLE_AF_DAC |
          BK4819_REG_30_ENABLE_DISC_MODE | BK4819_REG_30_ENABLE_PLL_VCO |
          BK4819_REG_30_DISABLE_PA_GAIN | BK4819_REG_30_DISABLE_MIC_ADC |
          BK4819_REG_30_DISABLE_TX_DSP | BK4819_REG_30_ENABLE_RX_DSP);
}

void BK4819_SetFilterBandwidth(BK4819_FilterBandwidth_t bw) {
  if (bw > 9)
    return;

  static const uint8_t rf[] = {0, 1, 1, 3, 1, 2, 3, 4, 5, 7};
  static const uint8_t wb[] = {0, 0, 1, 2, 1, 2, 2, 3, 4, 6};
  static const uint8_t af[] = {1, 2, 0, 3, 0, 0, 7, 6, 5, 4};
  static const uint8_t bs[] = {1, 1, 0, 0, 2, 2, 2, 2, 2, 2};

  /* как k1-fw: узкие полосы (<12 кГц) включают boost */
  const bool boost = bw < BK4819_FILTER_BW_12k;

  const uint16_t value = //
      (0u << 15)         //
      | (rf[bw] << 12)   //
      | (wb[bw] << 9)    // weak
      | (af[bw] << 6)    //
      | (bs[bw] << 4)    //
      | (1u << 3)        //
      | ((boost ? 1u : 0u) << 2) //
      | (0u << 0);       //

  BK4819_WriteRegister(BK4819_REG_43, value);
}

void BK4819_SetAF(BK4819_AF_Type_t af) {
  BK4819_WriteRegister(BK4819_REG_47, 0x6042 | (af << 8));
}

uint16_t BK4819_GetRegValue(RegisterSpec spec) {
  return (_ReadRegCached(spec.num) >> spec.offset) & spec.mask;
}

void BK4819_SetRegValue(RegisterSpec spec, uint16_t value) {
  uint16_t reg = BK4819_ReadRegister(spec.num);
  reg &= ~(spec.mask << spec.offset);
  BK4819_WriteRegister(spec.num, reg | (value << spec.offset));
}

void BK4819_SetModulation(ModulationType type) {
  bool isSsb = type == MOD_LSB || type == MOD_USB;
  BK4819_SetAF(MOD_TYPE_REG47_VALUES[type]);
  BK4819_SetRegValue(RS_AF_DAC_GAIN, BK4819_AF_DAC_GAIN);
  /* AFC выключаем только для SSB; на AM он нужен, как в стоке и k1-fw */
  BK4819_SetRegValue(RS_AFC_DIS, isSsb);
  if (type == MOD_WFM) {
    /* как k1-fw: WFM сама пишет полный REG_43 (широкая полоса) и
     * кварц 13 МГц; обычный SetFilterBandwidth её не трогает */
    BK4819_WriteRegister(BK4819_REG_43,
                         (7u << 12) | (7u << 9) | (3u << 4) | (1u << 3));
    BK4819_WriteRegister(0x3C, 20232); /* XTAL_0_13M */
    BK4819_SetRegValue(RS_IF_F, 14223);
  } else if (isSsb) {
    BK4819_SetRegValue(RS_XTAL_MODE, 3);
    BK4819_SetRegValue(RS_IF_F, 0);
  } else {
    BK4819_SetRegValue(RS_XTAL_MODE, 2);
    BK4819_SetRegValue(RS_IF_F, 10923);
  }

  /* RX-фильтр 3 кГц (стоковое слово), иначе AM остаётся без аудиофильтра */
  BK4819_WriteRegister(0x75, isSsb ? 0xFC13 : 0xF50B);

  uint16_t reg4A = 0x5430; // default

  if (isSsb || type == MOD_AM) {
    reg4A |= 0b1111111;
  } else {
    reg4A = (reg4A & ~0b1111111) | 46;
  }
  BK4819_WriteRegister(0x4A, reg4A);

  uint16_t r31 = BK4819_ReadRegister(0x31);
  if (type == MOD_AM) {
    BK4819_WriteRegister(0x31, r31 | 1);
    BK4819_WriteRegister(0x42, 0x6F5C);
    BK4819_WriteRegister(0x2A, 0x7434); // noise gate time constants
    BK4819_WriteRegister(0x2B, 0x0400);
    BK4819_WriteRegister(0x2F, 0x9990);
  } else {
    BK4819_WriteRegister(0x31, r31 & 0xFFFE);
    BK4819_WriteRegister(0x42, 0x6B5A);
    BK4819_WriteRegister(0x2A, 0x7400);
    BK4819_WriteRegister(0x2B, 0x0000);
    BK4819_WriteRegister(0x2F, 0x9890);
  }

  if (type == MOD_FM) {
    BK4819_WriteRegister(0x28, 0x0600); // noise gate FM
    BK4819_WriteRegister(0x2C, 0x6662); // emph/tx gain FM
  } else {
    BK4819_WriteRegister(0x28, 0x0B40);
    BK4819_WriteRegister(0x2C, 0x1822);
  }
  g_bk->lastModulation = type;
  BK4819_ApplyAFResponseRX(isSsb);
}

void BK4819_SquelchType(SquelchType t) {
  BK4819_WriteRegister(BK4819_REG_77, sqTypeValues[t] << 8);
}

void BK4819_SetupSquelch(SQL sq, uint8_t delayO, uint8_t delayC) {
  sq.no = Clamp(sq.no, 0, 127);
  sq.nc = Clamp(sq.nc, 0, 127);

  BK4819_WriteRegister(BK4819_REG_4D, 0xA000 | sq.gc);
  BK4819_WriteRegister(
      BK4819_REG_4E,
      (1u << 14) |                   //  1 ???
          (uint16_t)(delayO << 11) | // *5  squelch = open  delay .. 0 ~ 7
          (uint16_t)(delayC << 9) |  // *3  squelch = close delay .. 0 ~ 3
          sq.go);
  BK4819_WriteRegister(BK4819_REG_4F, (sq.nc << 8) | sq.no);
  BK4819_WriteRegister(BK4819_REG_78, (sq.ro << 8) | sq.rc);
}

uint16_t BK4819_GetRSSI(void) {
  return BK4819_ReadRegister(BK4819_REG_67) & 0x1FF;
}

uint8_t BK4819_GetNoise(void) {
  return BK4819_ReadRegister(BK4819_REG_65) & 0x7F;
}

uint8_t BK4819_GetRSSIRelative(void) {
  return (BK4819_ReadRegister(BK4819_REG_65) >> 8) & 0xFF;
}

uint8_t BK4819_GetGlitch(void) {
  return BK4819_ReadRegister(BK4819_REG_63) & 0xFF;
}

// AF TX/RX input amplitude (dB)
uint8_t BK4819_GetAfTxRx(void) {
  return BK4819_ReadRegister(BK4819_REG_6F) & 0x3F;
}

uint8_t BK4819_GetSNR(void) { return BK4819_ReadRegister(0x61) & 0xFF; }

uint16_t BK4819_GetVoiceAmplitude(void) { return BK4819_ReadRegister(0x64); }

bool BK4819_IsSquelchOpen(void) {
  return (BK4819_ReadRegister(BK4819_REG_0C) >> 1) & 1;
}

void BK4819_SetupPowerAmplifier(uint8_t power, uint32_t freq) {
  (void)freq;
  if (power == 0) {
    BK4819_WriteRegister(BK4819_REG_36, 0x0000);
    BK4819_WriteRegister(BK4819_REG_37, 0x1F0F);
    BK4819_WriteRegister(
        BK4819_REG_30,
        BK4819_REG_30_ENABLE_RX_LINK | BK4819_REG_30_ENABLE_AF_DAC |
            BK4819_REG_30_ENABLE_DISC_MODE |
            (1 << 15) | /* VCO cal; the register is 16 bits wide */
            BK4819_REG_30_ENABLE_PLL_VCO | BK4819_REG_30_ENABLE_RX_DSP);
  }
}

void BK4819_SetDeviation(uint16_t dev10) {
  if (dev10 > 0x0FFFu)
    dev10 = 0x0FFFu;
  uint16_t r = BK4819_ReadRegister(0x40);
  BK4819_WriteRegister(0x40, (r & ~0x0FFFu) | dev10 | (1u << 12));
}

void BK4819_SetTailDetection(uint32_t freq10) {
  if (!freq10)
    return;
  BK4819_WriteRegister(BK4819_REG_07,
                       BK4819_REG_07_MODE_CTC2 |
                           ((253910u + freq10 / 2u) / freq10));
}

void BK4819_PrepareTransmit(void) {
  BK4819_WriteRegister(BK4819_REG_48, 0);
  BK4819_WriteRegister(BK4819_REG_49, 0);
  BK4819_WriteRegister(BK4819_REG_7B, 0x8420);
  if (Settings_Get(SET_STE))
    BK4819_SetTailDetection(550);
}

void BK4819_ToggleGpioOut(BK4819_GPIO_PIN_t pin, bool enable) {
  const uint16_t pin_bit = 0x40U >> pin;

  if (enable) {
    g_bk->gpioOutState |= pin_bit;
  } else {
    g_bk->gpioOutState &= ~pin_bit;
  }

  BK4819_WriteRegister(BK4819_REG_33, g_bk->gpioOutState);
}

uint16_t BK4819_GetGpioOutState(void) { return g_bk->gpioOutState; }

void BK4819_SetGpioOutState(uint16_t state) {
  g_bk->gpioOutState = state;
  BK4819_WriteRegister(BK4819_REG_33, state);
}

void BK4819_InvalidateFrequencyCache(void) {
  g_bk->freqCacheLow = 0xFFFFFFFFu;
  g_bk->freqCacheHigh = 0xFFFFFFFFu;
}

uint16_t BK4819_GetFilter() {
  return g_chips[0].gpioOutState &
         (FILTER_HF | FILTER_VHF | FILTER_UHF | FILTER_800);
}

static bool s_filterOverrideOn;
static Filter s_filterOverride;

void BK4819_SelectFilter(Filter flt) {
  const uint16_t all = FILTER_HF | FILTER_VHF | FILTER_UHF | FILTER_800;
  g_chips[0].gpioOutState &= ~all;
  g_chips[0].gpioOutState |= flt;

  BK4819_SelectChip(0);
  BK4819_WriteRegister(BK4819_REG_33, g_chips[0].gpioOutState);
  if (g_bk != &g_chips[0]) {
    BK4819_SelectChip(1);
  }
}

void BK4819_SetFilterOverride(Filter flt, bool on) {
  s_filterOverrideOn = on;
  s_filterOverride = flt;
  lastBand = BAND_UNSET; /* при возврате в AUTO авто-выбор сработает сразу */
  if (on)
    BK4819_SelectFilter(flt);
}

void BK4819_InvalidateFilterCache(void) { lastBand = BAND_UNSET; }

void BK4819_SelectFilterByFrequency(uint32_t f) {
  const uint16_t all = FILTER_HF | FILTER_VHF | FILTER_UHF | FILTER_800;

  if (s_filterOverrideOn) {
    /* В ручном режиме частота фильтр не меняет. */
    if ((g_chips[0].gpioOutState & all) != s_filterOverride)
      BK4819_SelectFilter(s_filterOverride);
    return;
  }

  BandState_t band = getBand(f);
  if (band == lastBand) {
    return;
  }
  lastBand = band;
  Filter flt;
  if (band == BAND_HF)
    flt = FILTER_HF;
  else if (band == BAND_VHF)
    flt = FILTER_VHF;
  else if (band == BAND_UHF)
    flt = FILTER_UHF;
  else
    flt = FILTER_800;

  BK4819_SelectFilter(flt);
}

void BK4819_ToggleFilter(Filter flt, bool on) {
  if (on) {
    g_chips[0].gpioOutState |= flt;
  } else {
    g_chips[0].gpioOutState &= ~flt;
  }

  BK4819_SelectChip(0);
  BK4819_WriteRegister(BK4819_REG_33, g_chips[0].gpioOutState);
  if (g_bk != &g_chips[0]) {
    BK4819_SelectChip(1);
  }
}

void BK4819_SelectB(bool on) {
  BK4819_SelectChip(1);
  BK4819_ToggleGpioOut(BK4819_GPIO2_VHF_RX, on);
  if (g_bk != &g_chips[1]) {
    BK4819_SelectChip(0);
  }
}

void BK4819_ToggleAFBit(bool enable) {
  uint16_t reg = BK4819_ReadRegister(BK4819_REG_47);
  reg &= ~(1 << 8);
  if (enable) {
    reg |= 1 << 8;
  }
  BK4819_WriteRegister(BK4819_REG_47, reg);
}

void BK4819_ToggleAFDAC(bool enable) {
  uint16_t reg = BK4819_ReadRegister(BK4819_REG_30);
  reg &= ~BK4819_REG_30_ENABLE_AF_DAC;
  if (enable) {
    reg |= BK4819_REG_30_ENABLE_AF_DAC;
  }
  BK4819_WriteRegister(BK4819_REG_30, reg);
}

void BK4819_EnterSubAu(void) {
  BK4819_WriteRegister(BK4819_REG_51,
                       BK4819_ReadRegister(BK4819_REG_51) & ~0x8000);
}

void BK4819_ExitSubAu(void) {
  BK4819_WriteRegister(BK4819_REG_51,
                       BK4819_ReadRegister(BK4819_REG_51) | 0x8000);
}

void BK4819_EnableDTMF(void) {
  BK4819_WriteRegister(BK4819_REG_21, 0x06D8);
  /* Порог 24, до 14 символов, биты 15/6 — как в k1-fw. */
  BK4819_WriteRegister(BK4819_REG_24,
                       (1U << 15) | (24U << 7) | (1U << 6) |
                           BK4819_REG_24_ENABLE | BK4819_REG_24_SELECT_DTMF |
                           (14U << 0));
}

void BK4819_DisableDTMF(void) { BK4819_WriteRegister(BK4819_REG_24, 0); }

uint8_t BK4819_GetDTMF_5TONE_Code(void) {
  return (BK4819_ReadRegister(BK4819_REG_0B) >> 8) & 0x0F;
}

/* Скан неизвестного CTCSS/DCS: REG_51 = 0x0300 (режим полосы субтонов).
 * Чип заполняет REG_68/69/6A примерно за 0.6 с; на обычном приёме
 * возвращаем REG_51 в 0. */
void BK4819_EnableCxCSSScan(void) {
  BK4819_WriteRegister(BK4819_REG_51, 0x0300);
}

void BK4819_DisableCxCSSScan(void) { BK4819_WriteRegister(BK4819_REG_51, 0); }

BK4819_CssScanResult_t BK4819_GetCxCSSScanResult(uint32_t *pCdcssFreq,
                                                 uint16_t *pCtcssFreq) {
  uint16_t high = BK4819_ReadRegister(BK4819_REG_69);
  if ((high & 0x8000) == 0) {
    uint16_t low = BK4819_ReadRegister(BK4819_REG_6A);
    *pCdcssFreq = ((uint32_t)(high & 0xFFF) << 12) | (low & 0xFFF);
    return BK4819_CSS_RESULT_CDCSS;
  }
  uint16_t low = BK4819_ReadRegister(BK4819_REG_68);
  if ((low & 0x8000) == 0) {
    /* Частота CTCSS в десятых герца: REG_68 / 20.64888 * 10. */
    *pCtcssFreq = (uint16_t)(((uint32_t)(low & 0x1FFF) * 4843) / 10000);
    return BK4819_CSS_RESULT_CTCSS;
  }
  return BK4819_CSS_RESULT_NOT_FOUND;
}

void BK4819_SetCTCSSFrequency(uint16_t freq) {
  BK4819_WriteRegister(BK4819_REG_51, BK4819_REG_51_ENABLE_CxCSS |
                                          BK4819_REG_51_MODE_CTCSS | (3 << 0));
  BK4819_WriteRegister(BK4819_REG_07,
                       BK4819_REG_07_MODE_CTC1 | scale_freq(freq));
}

void BK4819_SetCDCSSCodeWord(uint32_t codeWord) {
  BK4819_WriteRegister(BK4819_REG_51, BK4819_REG_51_ENABLE_CxCSS |
                                          BK4819_REG_51_MODE_CDCSS | (7 << 0));
  BK4819_WriteRegister(BK4819_REG_07, BK4819_REG_07_MODE_CDCSS);
  BK4819_WriteRegister(BK4819_REG_08, (codeWord >> 0) & 0xFFF);
  BK4819_WriteRegister(BK4819_REG_08, 0x8000 | ((codeWord >> 12) & 0xFFF));
}

void BK4819_SetScrambler(uint8_t scrambler) {
  if (scrambler == 0) {
    uint16_t v = BK4819_ReadRegister(BK4819_REG_48);
    BK4819_WriteRegister(BK4819_REG_48, v & 0xFFFC);
  } else {
    BK4819_WriteRegister(BK4819_REG_48,
                         (BK4819_ReadRegister(BK4819_REG_48) & 0xFFFC) |
                             (scrambler & 3));
    BK4819_WriteRegister(BK4819_REG_46, 0x6000 | ((scrambler & 0x3F) << 4) | 8);
  }
}

void BK4819_TurnsOffTones_TurnsOnRX(void) {
  BK4819_WriteRegister(BK4819_REG_70, 0);
  BK4819_WriteRegister(BK4819_REG_30, BK4819_REG_30_ENABLE_RX_LINK |
                                          BK4819_REG_30_ENABLE_AF_DAC |
                                          BK4819_REG_30_ENABLE_DISC_MODE |
                                          BK4819_REG_30_ENABLE_PLL_VCO |
                                          BK4819_REG_30_ENABLE_RX_DSP);
}

void BK4819_EnterTxMute(void) { BK4819_WriteRegister(BK4819_REG_50, 0xBB20); }

void BK4819_ExitTxMute(void) { BK4819_WriteRegister(BK4819_REG_50, 0x3B20); }

bool BK4819_GetFrequencyScanResult(uint32_t *pFrequency) {
  uint16_t high = BK4819_ReadRegister(BK4819_REG_0D);
  bool finished = (high & 0x8000) == 0;
  if (finished) {
    uint16_t low = BK4819_ReadRegister(BK4819_REG_0E);
    *pFrequency = (uint32_t)((high & 0x7FF) << 16) | low;
  }
  return finished;
}
void BK4819_EnableFrequencyScan(void) {
  BK4819_WriteRegister(BK4819_REG_32, 0x0245);
}

void BK4819_EnableFrequencyScanEx(FreqScanTime time) {
  BK4819_WriteRegister(BK4819_REG_32, 0x0245 | (time << 14));
}

void BK4819_EnableFrequencyScanEx2(FreqScanTime time, uint16_t hz) {
  /* REG_32: <15:14> время скана, <13:1> порог, <0> enable.
   * hz — младшие 14 бит как в UV-K5/стоке: 0x244 (по умолчанию), 0x580.
   * Раньше здесь был hz << 1, из-за чего в регистр уходило 0x489 вместо
   * 0x245 и счётчик не срабатывал. */
  BK4819_WriteRegister(BK4819_REG_32, (time << 14) | (hz & 0x3FFF) | 1);
}

void BK4819_DisableFrequencyScan(void) {
  BK4819_WriteRegister(BK4819_REG_32, 0x0244);
}

void BK4819_StopScan(void) {
  BK4819_DisableFrequencyScan();
  BK4819_Idle();
}

void BK4819_SelectFilterEx(Filter filter) {
  const uint16_t PIN_BIT_VHF = 0x40U >> BK4819_GPIO2_VHF_RX;
  const uint16_t PIN_BIT_UHF = 0x40U >> BK4819_GPIO1_UHF_RX;

  if (filter == FILTER_VHF) {
    g_bk->gpioOutState |= PIN_BIT_VHF;
    g_bk->gpioOutState &= ~PIN_BIT_UHF;
  } else if (filter == FILTER_UHF) {
    g_bk->gpioOutState |= PIN_BIT_UHF;
    g_bk->gpioOutState &= ~PIN_BIT_VHF;
  } else {
    g_bk->gpioOutState &= ~(PIN_BIT_VHF | PIN_BIT_UHF);
  }

  BK4819_WriteRegister(BK4819_REG_33, g_bk->gpioOutState);
}
