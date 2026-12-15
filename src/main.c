// ---------------------------------------------------------------------------
// Walnut-CGB settings
// ---------------------------------------------------------------------------
#define ENABLE_LCD    1
#define ENABLE_SOUND  1
#define ENABLE_SDCARD 1
#define WALNUT_GB_HIGH_LCD_ACCURACY 0

// ---------------------------------------------------------------------------
// C headers
// ---------------------------------------------------------------------------
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <hardware/gpio.h>

// ---------------------------------------------------------------------------
// RP2040 headers
// ---------------------------------------------------------------------------
#include <hardware/pio.h>
#include <hardware/clocks.h>
#include <hardware/dma.h>
#include <hardware/spi.h>
#include <hardware/sync.h>
#include <hardware/flash.h>
#include <hardware/timer.h>
#include <hardware/vreg.h>
#include <pico/bootrom.h>
#include <pico/stdio.h>
#include <pico/stdlib.h>
#include <pico/multicore.h>
#include <sys/unistd.h>
#include <hardware/irq.h>

// ---------------------------------------------------------------------------
// Project headers
// ---------------------------------------------------------------------------
#include "hedley.h"
#include "minigb_apu.h"
#include "walnut_cgb.h"
#include "ST7735_TFT.h"   // Sprig screen driver
#include "sdcard.h"
#include "i2s.h"
#include "gbcolors.h"

// ---------------------------------------------------------------------------
// Sprig GPIO definitions
// ---------------------------------------------------------------------------

// Buttons
#define GPIO_W       5    // GB UP
#define GPIO_S       7    // GB DOWN
#define GPIO_A_BTN   6    // GB LEFT (renamed to avoid clash with GB struct 'a')
#define GPIO_D       8    // GB RIGHT
#define GPIO_I      12    // GB START
#define GPIO_K      14    // GB B
#define GPIO_J      13    // GB SELECT
#define GPIO_L      15    // GB A

// SD card CS — shares SPI0 bus with LCD (LCD CS = GP20, defined in ST7735_TFT.h)
#define GPIO_SD_CS  21
#define FLASH_ROM_SLOT_SIZE (1024u * 1024u)

static inline bool button_is_released(const uint32_t gpio_state,
									  const uint gpio)
{
	return ((gpio_state >> gpio) & 1u) != 0;
}

// LCD dimensions
#define LCD_WIDTH  160
#define LCD_HEIGHT 128
#define GB_LCD_HEIGHT 144
#define LCD_LINE_SKIP 0xFF
#define MENU_ROW_HEIGHT 8
#define ROMS_PER_PAGE (LCD_HEIGHT / MENU_ROW_HEIGHT)
#define MENU_TEXT_X 2
#define MENU_TEXT_Y_OFFSET 1
#define MENU_CHAR_WIDTH 4
#define MENU_MAX_CHARS ((LCD_WIDTH - MENU_TEXT_X) / MENU_CHAR_WIDTH)

// ---------------------------------------------------------------------------
// LCD helpers built on top of ST7735_TFT.h macros/functions
// ---------------------------------------------------------------------------

/**
 * Set a single-row address window on the ST7735 and begin RAMWR.
 * CS is left LOW after this call; caller must push pixels then call
 * tft_cs_high() when done.
 */
static inline void st7735_set_row_window(uint8_t row)
{
	tft_cs_low();

	// Column: 0 .. LCD_WIDTH-1
	spi_command(ST7735_CASET);
	spi_data(0x00, 0x00, 0x00, (uint8_t)(LCD_WIDTH - 1));

	// Row: row .. row  (single-line window)
	spi_command(ST7735_RASET);
	spi_data(0x00, row, 0x00, row);

	// Open RAMWR
	spi_command(ST7735_RAMWR);
	tft_dc_high();
	// CS stays low; caller writes pixels then pulls CS high
}

/** Fill the entire LCD with one colour. */
static void sprig_lcd_clear(uint16_t colour)
{
	st7735_fill_start();
	for (uint32_t i = 0; i < (uint32_t)LCD_WIDTH * LCD_HEIGHT; i++)
		st7735_fill_send(colour);
	st7735_fill_finish();
}

/** Draw a solid colour rectangle (used by the ROM selector menu). */
static void lcd_fill_rect(uint8_t x0, uint8_t y0,
						  uint8_t w,  uint8_t h, uint16_t colour)
{
	if (w == 0 || h == 0 || x0 >= LCD_WIDTH || y0 >= LCD_HEIGHT ||
		(uint16_t)x0 + w > LCD_WIDTH || (uint16_t)y0 + h > LCD_HEIGHT)
		return;

	tft_cs_low();
	spi_command(ST7735_CASET);
	spi_data(0x00, x0, 0x00, (uint8_t)(x0 + w - 1));
	spi_command(ST7735_RASET);
	spi_data(0x00, y0, 0x00, (uint8_t)(y0 + h - 1));
	spi_command(ST7735_RAMWR);
	tft_dc_high();
	static uint8_t rowbuf[LCD_WIDTH * 2];
	uint8_t hi = (uint8_t)(colour >> 8);
	uint8_t lo = (uint8_t)(colour & 0xFF);
	for (uint16_t i = 0; i < w; i++) {
		rowbuf[i * 2] = hi;
		rowbuf[i * 2 + 1] = lo;
	}
	for (uint16_t row = 0; row < h; row++)
		spi_write_blocking(SPI_TFT_PORT, rowbuf, w * 2);
	tft_cs_high();
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------
#if ENABLE_SOUND
uint16_t *stream;
#endif

// ---------------------------------------------------------------------------
// ROM / RAM
// ---------------------------------------------------------------------------
#define FLASH_TARGET_OFFSET (1024 * 1024)
const uint8_t *rom = (const uint8_t *)(XIP_BASE + FLASH_TARGET_OFFSET);
static unsigned char rom_bank0[ROM_BANK_SIZE];
static uint8_t       ram[0x20000];
static uint32_t      rom_size;
static bool          rom_load_incomplete;

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------
static int lcd_line_busy = 0;
static palette_t palette;
static uint16_t dmg_spi_palette[64];
static uint8_t   manual_palette_selected = 0;
static uint8_t gb_to_lcd_line[GB_LCD_HEIGHT];
static bool gb_to_lcd_line_ready = false;

static void update_dmg_spi_palette(void)
{
	while (__atomic_load_n(&lcd_line_busy, __ATOMIC_ACQUIRE))
		tight_loop_contents();

	for (unsigned pixel = 0; pixel < 64; pixel++) {
		unsigned layer = (pixel & LCD_PALETTE_ALL) >> 4;
		if (layer >= 3)
			layer = 2;
		const uint16_t colour = palette[layer][pixel & 3u];
		dmg_spi_palette[pixel] =
			(uint16_t)((colour << 8) | (colour >> 8));
	}
}

static struct {
	unsigned a      : 1;
	unsigned b      : 1;
	unsigned select : 1;
	unsigned start  : 1;
	unsigned right  : 1;
	unsigned left   : 1;
	unsigned up     : 1;
	unsigned down   : 1;
} prev_joypad_bits;

// ---------------------------------------------------------------------------
// Multicore command structure
// ---------------------------------------------------------------------------
union core_cmd {
	struct {
		#define CORE_CMD_NOP      0
		#define CORE_CMD_LCD_LINE 1
		uint8_t cmd;
		uint8_t unused1;
		uint8_t unused2;
		uint8_t data;
	};
	uint32_t full;
};

static uint8_t pixels_buffer[LCD_WIDTH];
static uint16_t cgb_pixels_buffer[LCD_WIDTH];
static bool cgb_pixels_ready;

static uint16_t menu_glyph_bits(char c)
{
#define GLYPH(r0, r1, r2, r3, r4) \
	((uint16_t)(((r0) << 12) | ((r1) << 9) | ((r2) << 6) | ((r3) << 3) | (r4)))
	const char uc = (char)toupper((unsigned char)c);
	switch (uc) {
		case 'A': return GLYPH(7, 5, 7, 5, 5);
		case 'B': return GLYPH(6, 5, 6, 5, 6);
		case 'C': return GLYPH(7, 4, 4, 4, 7);
		case 'D': return GLYPH(6, 5, 5, 5, 6);
		case 'E': return GLYPH(7, 4, 6, 4, 7);
		case 'F': return GLYPH(7, 4, 6, 4, 4);
		case 'G': return GLYPH(7, 4, 5, 5, 7);
		case 'H': return GLYPH(5, 5, 7, 5, 5);
		case 'I': return GLYPH(7, 2, 2, 2, 7);
		case 'J': return GLYPH(1, 1, 1, 5, 2);
		case 'K': return GLYPH(5, 5, 6, 5, 5);
		case 'L': return GLYPH(4, 4, 4, 4, 7);
		case 'M': return GLYPH(5, 7, 7, 5, 5);
		case 'N': return GLYPH(5, 7, 7, 7, 5);
		case 'O': return GLYPH(7, 5, 5, 5, 7);
		case 'P': return GLYPH(7, 5, 7, 4, 4);
		case 'Q': return GLYPH(7, 5, 5, 7, 1);
		case 'R': return GLYPH(7, 5, 7, 5, 5);
		case 'S': return GLYPH(7, 4, 7, 1, 7);
		case 'T': return GLYPH(7, 2, 2, 2, 2);
		case 'U': return GLYPH(5, 5, 5, 5, 7);
		case 'V': return GLYPH(5, 5, 5, 5, 2);
		case 'W': return GLYPH(5, 5, 7, 7, 5);
		case 'X': return GLYPH(5, 5, 2, 5, 5);
		case 'Y': return GLYPH(5, 5, 2, 2, 2);
		case 'Z': return GLYPH(7, 1, 2, 4, 7);
		case '0': return GLYPH(7, 5, 5, 5, 7);
		case '1': return GLYPH(2, 6, 2, 2, 7);
		case '2': return GLYPH(7, 1, 7, 4, 7);
		case '3': return GLYPH(7, 1, 7, 1, 7);
		case '4': return GLYPH(5, 5, 7, 1, 1);
		case '5': return GLYPH(7, 4, 7, 1, 7);
		case '6': return GLYPH(7, 4, 7, 5, 7);
		case '7': return GLYPH(7, 1, 1, 1, 1);
		case '8': return GLYPH(7, 5, 7, 5, 7);
		case '9': return GLYPH(7, 5, 7, 1, 7);
		case '.': return GLYPH(0, 0, 0, 0, 2);
		case '-': return GLYPH(0, 0, 7, 0, 0);
		case '_': return GLYPH(0, 0, 0, 0, 7);
		case ' ': return GLYPH(0, 0, 0, 0, 0);
		default:  return GLYPH(7, 1, 2, 0, 2);
	}
#undef GLYPH
}

static void lcd_draw_char3x5(uint8_t x, uint8_t y, char c,
							 uint16_t foreground, uint16_t background)
{
	const uint16_t glyph = menu_glyph_bits(c);
	uint8_t pixels[3 * 5 * 2];
	for (uint8_t row = 0; row < 5; row++) {
		for (uint8_t col = 0; col < 3; col++) {
			const uint8_t bit_index = (uint8_t)(14 - ((row * 3) + col));
			const uint16_t colour = ((glyph >> bit_index) & 1u) ?
				foreground : background;
			const uint8_t offset = (uint8_t)((row * 3 + col) * 2);
			pixels[offset] = (uint8_t)(colour >> 8);
			pixels[offset + 1] = (uint8_t)colour;
		}
	}

	tft_cs_low();
	spi_command(ST7735_CASET);
	spi_data(0x00, x, 0x00, (uint8_t)(x + 2));
	spi_command(ST7735_RASET);
	spi_data(0x00, y, 0x00, (uint8_t)(y + 4));
	spi_command(ST7735_RAMWR);
	tft_dc_high();
	spi_write_blocking(SPI_TFT_PORT, pixels, sizeof(pixels));
	tft_cs_high();
}

static void lcd_draw_text3x5(uint8_t x, uint8_t y, const char *text,
							 uint16_t foreground, uint16_t background)
{
	uint8_t i = 0;
	while (text[i] && i < MENU_MAX_CHARS) {
		lcd_draw_char3x5((uint8_t)(x + (i * MENU_CHAR_WIDTH)), y, text[i],
						 foreground, background);
		i++;
	}
}

static void draw_selector_row(uint8_t row, const char *name, bool selected)
{
	const uint8_t y = (uint8_t)(row * MENU_ROW_HEIGHT);
	const uint16_t bg = selected ? ST7735_RED : ST7735_WHITE;
	const uint16_t fg = selected ? ST7735_WHITE : ST7735_BLACK;

	lcd_fill_rect(0, y, LCD_WIDTH, MENU_ROW_HEIGHT - 1, bg);
	lcd_draw_text3x5(MENU_TEXT_X, (uint8_t)(y + MENU_TEXT_Y_OFFSET), name,
					 fg, bg);
}

static void controller_test_menu(void)
{
	static const struct {
		uint gpio;
		const char *label;
	} buttons[] = {
		{ GPIO_W, "W UP" }, { GPIO_S, "S DOWN" },
		{ GPIO_A_BTN, "A LEFT" }, { GPIO_D, "D RIGHT" },
		{ GPIO_I, "I START" }, { GPIO_J, "J SELECT" },
		{ GPIO_K, "K B" }, { GPIO_L, "L A" },
	};
	bool previous[sizeof(buttons) / sizeof(buttons[0])];
	const size_t button_count = sizeof(buttons) / sizeof(buttons[0]);

	sprig_lcd_clear(ST7735_WHITE);
	draw_selector_row(0, "CONTROLLER TEST", true);
	for (size_t i = 0; i < button_count; i++) {
		previous[i] = true;
		draw_selector_row((uint8_t)(i + 1), buttons[i].label, false);
	}
	draw_selector_row(9, "START+SELECT EXIT", false);

	while (true) {
		const uint32_t gpio_state = gpio_get_all();
		bool start = button_is_released(gpio_state, GPIO_I);
		bool select = button_is_released(gpio_state, GPIO_J);
		if (!start && !select)
			break;

		for (size_t i = 0; i < button_count; i++) {
			bool released = button_is_released(gpio_state, buttons[i].gpio);
			if (released != previous[i]) {
				draw_selector_row((uint8_t)(i + 1), buttons[i].label,
								  !released);
				previous[i] = released;
			}
		}
		sleep_ms(20);
	}

	while (!gpio_get(GPIO_I) || !gpio_get(GPIO_J))
		sleep_ms(10);
}

static void init_lcd_scale_lut(void)
{
	if (gb_to_lcd_line_ready)
		return;

	uint8_t prev_line = 0xFF;
	for (uint8_t gb_line = 0; gb_line < GB_LCD_HEIGHT; gb_line++) {
		const uint8_t lcd_line =
		(uint8_t)(((uint16_t)gb_line * LCD_HEIGHT) / GB_LCD_HEIGHT);

		if (lcd_line == prev_line) {
			gb_to_lcd_line[gb_line] = LCD_LINE_SKIP;
		} else {
			gb_to_lcd_line[gb_line] = lcd_line;
			prev_line = lcd_line;
		}
	}

	gb_to_lcd_line_ready = true;
}

#define putstdio(x) write(1, x, strlen(x))

// ---------------------------------------------------------------------------
// GB callbacks
// ---------------------------------------------------------------------------
static bool rom_size_from_code(uint8_t code, uint32_t *size)
{
	if (code > 5)
		return false;

	*size = 0x8000u << code;
	return *size <= FLASH_ROM_SLOT_SIZE;
}

static bool rom_header_checksum_valid(const uint8_t *header)
{
	uint8_t checksum = 0;
	for (uint16_t i = 0x134; i <= 0x14C; i++)
		checksum = (uint8_t)(checksum - header[i] - 1);
	return checksum == header[ROM_HEADER_CHECKSUM_LOC];
}

uint8_t gb_rom_read(struct gb_s *gb, const uint_fast32_t addr)
{
	(void)gb;
	if (addr >= rom_size)
		return 0xFF;
	if (addr < sizeof(rom_bank0))
		return rom_bank0[addr];
	return rom[addr];
}

uint16_t gb_rom_read16(struct gb_s *gb, const uint_fast32_t addr)
{
	(void)gb;
	if (rom_size < sizeof(uint16_t) ||
		addr > rom_size - sizeof(uint16_t))
		return UINT16_MAX;

	if (addr <= sizeof(rom_bank0) - sizeof(uint16_t)) {
		const uint8_t *src = rom_bank0 + addr;
		if (((uintptr_t)src & 1u) == 0)
			return *(const uint16_t *)src;
		return (uint16_t)src[0] | ((uint16_t)src[1] << 8);
	}

	const uint8_t *src = rom + addr;
	if (((uintptr_t)src & 1u) == 0)
		return *(const uint16_t *)src;
	return (uint16_t)src[0] | ((uint16_t)src[1] << 8);
}

uint32_t gb_rom_read32(struct gb_s *gb, const uint_fast32_t addr)
{
	(void)gb;
	if (rom_size < sizeof(uint32_t) ||
		addr > rom_size - sizeof(uint32_t))
		return UINT32_MAX;

	if (addr <= sizeof(rom_bank0) - sizeof(uint32_t)) {
		const uint8_t *src = rom_bank0 + addr;
		if (((uintptr_t)src & 3u) == 0)
			return *(const uint32_t *)src;
		return (uint32_t)src[0] |
			   ((uint32_t)src[1] << 8) |
			   ((uint32_t)src[2] << 16) |
			   ((uint32_t)src[3] << 24);
	}
	const uint8_t *src = rom + addr;
	if (((uintptr_t)src & 3u) == 0)
		return *(const uint32_t *)src;
	return (uint32_t)src[0] |
		   ((uint32_t)src[1] << 8) |
		   ((uint32_t)src[2] << 16) |
		   ((uint32_t)src[3] << 24);
}

uint8_t gb_cart_ram_read(struct gb_s *gb, const uint_fast32_t addr)
{
	(void)gb;
	if (addr >= sizeof(ram))
		return 0xFF;
	return ram[addr];
}

void gb_cart_ram_write(struct gb_s *gb, const uint_fast32_t addr,
					   const uint8_t val)
{
	if (addr >= sizeof(ram))
		return;
	ram[addr] = val;
}

void gb_error(struct gb_s *gb, const enum gb_error_e gb_err,
			  const uint16_t addr)
{
	const char *gb_err_str[4] = {
		"UNKNOWN", "INVALID OPCODE", "INVALID READ", "INVALID WRITE"
	};
	printf("Error %d: %s at %04X\n", gb_err, gb_err_str[gb_err], addr);
}

// ---------------------------------------------------------------------------
// SD card helpers
// ---------------------------------------------------------------------------
#if ENABLE_SDCARD

void read_cart_ram_file(struct gb_s *gb)
{
	char filename[16];
	uint_fast32_t save_size;
	UINT br = 0;
	memset(ram, 0xFF, sizeof(ram));

	gb_get_rom_name(gb, filename);
	save_size = gb_get_save_size(gb);
	if (save_size > 0) {
		if (save_size > sizeof(ram)) {
			printf("E save size exceeds RAM capacity: %lu\n",
				   (unsigned long)save_size);
			return;
		}
		sd_card_t *pSD = sd_get_by_num(0);
		FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
		if (FR_OK != fr) {
			printf("E f_mount: %s (%d)\n", FRESULT_str(fr), fr);
			return;
		}
		FIL fil;
		fr = f_open(&fil, filename, FA_READ);
		if (fr == FR_OK) {
			FSIZE_t file_size = f_size(&fil);
			UINT read_size = file_size < save_size ? (UINT)file_size : (UINT)save_size;
			if (file_size > save_size)
				printf("W save file exceeds cartridge RAM; ignoring excess data\n");
			fr = f_read(&fil, ram, read_size, &br);
			if (fr != FR_OK)
				printf("E f_read(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
			else if (br != read_size)
				printf("E short save read for %s: %u/%u bytes\n",
					   filename, br, read_size);
			fr = f_close(&fil);
			if (fr != FR_OK)
				printf("E f_close(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
		} else {
			printf("E f_open(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
		}
		f_unmount(pSD->pcName);
	}
	printf("I read_cart_ram_file(%s) DONE\n", filename);
}

void write_cart_ram_file(struct gb_s *gb)
{
	char filename[16];
	uint_fast32_t save_size;
	UINT bw;

	gb_get_rom_name(gb, filename);
	save_size = gb_get_save_size(gb);
	if (save_size > 0) {
		if (save_size > sizeof(ram)) {
			printf("E save size exceeds RAM capacity: %lu\n",
				   (unsigned long)save_size);
			return;
		}
		sd_card_t *pSD = sd_get_by_num(0);
		FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
		if (FR_OK != fr) {
			printf("E f_mount: %s (%d)\n", FRESULT_str(fr), fr);
			return;
		}
		FIL fil;
		fr = f_open(&fil, filename, FA_CREATE_ALWAYS | FA_WRITE);
		if (fr == FR_OK) {
			fr = f_write(&fil, ram, (UINT)save_size, &bw);
			if (fr != FR_OK)
				printf("E f_write(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
			else if (bw != save_size)
				printf("E short save write for %s: %u/%lu bytes\n",
					   filename, bw, (unsigned long)save_size);
			fr = f_close(&fil);
			if (fr != FR_OK)
				printf("E f_close(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
		} else {
			printf("E f_open(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
		}
		f_unmount(pSD->pcName);
	}
	printf("I write_cart_ram_file(%s) DONE\n", filename);
}

static bool is_game_rom(const char *filename)
{
	size_t length = strlen(filename);
	if (length < 3)
		return false;

	const char *extension = filename + length - 3;
	if (tolower((unsigned char)extension[0]) == '.' &&
		tolower((unsigned char)extension[1]) == 'g' &&
		tolower((unsigned char)extension[2]) == 'b')
		return true;

	return length >= 4 &&
		   tolower((unsigned char)filename[length - 4]) == '.' &&
		   tolower((unsigned char)filename[length - 3]) == 'g' &&
		   tolower((unsigned char)filename[length - 2]) == 'b' &&
		   tolower((unsigned char)filename[length - 1]) == 'c';
}

bool load_cart_rom_file(const char *filename)
{
	UINT br;
	static uint8_t buffer[FLASH_SECTOR_SIZE];
	sd_card_t *pSD = sd_get_by_num(0);
	FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
	if (FR_OK != fr) {
		printf("E f_mount: %s (%d)\n", FRESULT_str(fr), fr);
		return false;
	}

	FIL fil;
	fr = f_open(&fil, filename, FA_READ);
	bool loaded = false;
	if (fr == FR_OK) {
		FSIZE_t remaining = f_size(&fil);
		if (remaining < 0x150 || remaining > FLASH_ROM_SLOT_SIZE) {
			printf("E ROM size out of range for flash slot: %lu bytes\n",
				   (unsigned long)remaining);
		} else {
			uint32_t expected_rom_size;
			UINT requested = remaining < sizeof(buffer) ?
				(UINT)remaining : sizeof(buffer);
			fr = f_read(&fil, buffer, requested, &br);
			if (fr != FR_OK || br != requested) {
				printf("E ROM header read failed for %s: %s (%d), %u/%u bytes\n",
					   filename, FRESULT_str(fr), fr, br, requested);
			} else if (!rom_size_from_code(buffer[0x148], &expected_rom_size) ||
					   buffer[0x149] > 5 || remaining < expected_rom_size ||
					   !rom_header_checksum_valid(buffer)) {
				printf("E invalid or unsupported ROM header in %s\n", filename);
			} else {
				uint32_t offset = FLASH_TARGET_OFFSET;
				rom_size = 0;
				rom_load_incomplete = true;
				flash_range_erase(offset, FLASH_SECTOR_SIZE);
				flash_range_program(offset, buffer, FLASH_SECTOR_SIZE);
				offset += FLASH_SECTOR_SIZE;
				remaining -= br;

				while (remaining > 0) {
					requested = remaining < sizeof(buffer) ?
						(UINT)remaining : sizeof(buffer);
					memset(buffer, 0xFF, sizeof(buffer));
					fr = f_read(&fil, buffer, requested, &br);
					if (fr != FR_OK || br != requested) {
						printf("E ROM read failed for %s: %s (%d), %u/%u bytes\n",
							   filename, FRESULT_str(fr), fr, br, requested);
						break;
					}
					flash_range_erase(offset, FLASH_SECTOR_SIZE);
					flash_range_program(offset, buffer, FLASH_SECTOR_SIZE);
					offset += FLASH_SECTOR_SIZE;
					remaining -= br;
				}
				if (remaining == 0) {
					printf("I load_cart_rom_file(%s) DONE\n", filename);
					rom_size = expected_rom_size;
					rom_load_incomplete = false;
					loaded = true;
				}
			}
		}
		fr = f_close(&fil);
		if (fr != FR_OK)
			printf("E f_close(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
	} else {
		printf("E f_open(%s): %s (%d)\n", filename, FRESULT_str(fr), fr);
	}
	f_unmount(pSD->pcName);
	return loaded;
}

/**
 * Scan one page of Game Boy ROMs and draw their filenames on the LCD.
 * Returns the number of files found on this page.
 */
uint16_t rom_file_selector_display_page(char filename[ROMS_PER_PAGE][256],
										uint16_t num_page)
{
	sd_card_t *pSD = sd_get_by_num(0);
	DIR dj;
	FILINFO fno;
	FRESULT fr;

	fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
	if (FR_OK != fr) {
		printf("E f_mount: %s (%d)\n", FRESULT_str(fr), fr);
		return 0;
	}

	for (uint8_t i = 0; i < ROMS_PER_PAGE; i++)
		strcpy(filename[i], "");

	uint16_t num_file = 0;
	fr = f_opendir(&dj, "");
	if (fr == FR_OK) {
		uint32_t skip = (uint32_t)num_page * ROMS_PER_PAGE;
		while ((fr = f_readdir(&dj, &fno)) == FR_OK && fno.fname[0]) {
			if ((fno.fattrib & AM_DIR) || !is_game_rom(fno.fname))
				continue;
			if (skip > 0) {
				skip--;
				continue;
			}
			if (num_file >= ROMS_PER_PAGE)
				break;
			strncpy(filename[num_file], fno.fname,
					sizeof(filename[num_file]) - 1);
			filename[num_file][sizeof(filename[num_file]) - 1] = '\0';
			num_file++;
		}
		if (fr != FR_OK)
			printf("E f_readdir: %s (%d)\n", FRESULT_str(fr), fr);
		f_closedir(&dj);
	} else {
		printf("E f_opendir: %s (%d)\n", FRESULT_str(fr), fr);
	}
	f_unmount(pSD->pcName);

	// Draw list rows and game names
	sprig_lcd_clear(ST7735_BLACK);
	for (uint8_t i = 0; i < num_file; i++)
		draw_selector_row(i, filename[i], false);

	return num_file;
}

void rom_file_selector(void)
{
	uint16_t num_page = 0;
	static char filename[ROMS_PER_PAGE][256];
	uint16_t num_file;

	num_file = rom_file_selector_display_page(filename, num_page);

	uint8_t selected = 0;
	if (num_file > 0)
		draw_selector_row(0, filename[0], true);

	while (true) {
		const uint32_t gpio_state = gpio_get_all();
		bool up     = button_is_released(gpio_state, GPIO_W);
		bool down   = button_is_released(gpio_state, GPIO_S);
		bool left   = button_is_released(gpio_state, GPIO_A_BTN);
		bool right  = button_is_released(gpio_state, GPIO_D);
		bool btn_a  = button_is_released(gpio_state, GPIO_L);
		bool btn_b  = button_is_released(gpio_state, GPIO_K);
		bool btn_select = button_is_released(gpio_state, GPIO_J);
		bool btn_start = button_is_released(gpio_state, GPIO_I);

		if (!btn_select) {
			controller_test_menu();
			num_file = rom_file_selector_display_page(filename, num_page);
			if (num_file > 0 && selected < num_file)
				draw_selector_row(selected, filename[selected], true);
			continue;
		}

		// I alone: restart last game (ROM already in flash, skip load)
		if (!btn_start)
			break;

		// L or K: load selected ROM from SD and start
		if ((!btn_a || !btn_b) && num_file > 0) {
			if (load_cart_rom_file(filename[selected]))
				break;
			sleep_ms(250);
		}

		// S: move selection down
		if (!down && num_file > 0) {
			draw_selector_row(selected, filename[selected], false);
			selected = (selected + 1 >= num_file) ? 0 : selected + 1;
			draw_selector_row(selected, filename[selected], true);
			sleep_ms(150);
		}

		// W: move selection up
		if (!up && num_file > 0) {
			draw_selector_row(selected, filename[selected], false);
			selected = (selected == 0) ? num_file - 1 : selected - 1;
			draw_selector_row(selected, filename[selected], true);
			sleep_ms(150);
		}

		// D: next page
		if (!right) {
			num_page++;
			num_file = rom_file_selector_display_page(filename, num_page);
			if (num_file == 0) {
				num_page--;
				num_file = rom_file_selector_display_page(filename, num_page);
			}
			selected = 0;
			if (num_file > 0)
				draw_selector_row(0, filename[0], true);
			sleep_ms(150);
		}

		// A: previous page
		if (!left && num_page > 0) {
			num_page--;
			num_file = rom_file_selector_display_page(filename, num_page);
			selected = 0;
			if (num_file > 0)
				draw_selector_row(0, filename[0], true);
			sleep_ms(150);
		}

		tight_loop_contents();
	}
}

#endif /* ENABLE_SDCARD */

// ---------------------------------------------------------------------------
// LCD scanline rendering on core 1
// ---------------------------------------------------------------------------
#if ENABLE_LCD

static void core1_lcd_draw_line(const uint_fast8_t line)
{
	static uint16_t linebuf[LCD_WIDTH];

	while (!__atomic_load_n(&lcd_line_busy, __ATOMIC_ACQUIRE))
		tight_loop_contents();

	if (line >= LCD_HEIGHT) {
		__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_RELEASE);
		return;
	}

	// Swap RGB565 byte order for the little-endian RP2040 SPI stream.
	if (cgb_pixels_ready) {
		for (unsigned x = 0; x < LCD_WIDTH; x++) {
			const uint16_t colour = cgb_pixels_buffer[x];
			linebuf[x] = (uint16_t)((colour << 8) | (colour >> 8));
		}
	} else {
		for (unsigned x = 0; x < LCD_WIDTH; x++) {
			const uint8_t pixel = pixels_buffer[x];
			linebuf[x] = dmg_spi_palette[pixel & 0x3F];
		}
	}

	st7735_set_row_window(line);
	spi_write_blocking(SPI_TFT_PORT, (const uint8_t *)linebuf,
					   sizeof(linebuf));
	tft_cs_high();

	__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_RELEASE);
}

_Noreturn
void main_core1(void)
{
	union core_cmd cmd;

	// st7735_init() was already called on core0; just clear screen here.
	sprig_lcd_clear(ST7735_BLACK);

	while (1) {
		cmd.full = multicore_fifo_pop_blocking();
		switch (cmd.cmd) {
			case CORE_CMD_LCD_LINE:
				core1_lcd_draw_line(cmd.data);
				break;
			case CORE_CMD_NOP:
			default:
				break;
		}
	}
	HEDLEY_UNREACHABLE();
}

void lcd_draw_line(struct gb_s *gb, const uint8_t pixels[LCD_WIDTH],
				   const uint_fast8_t line)
{
	union core_cmd cmd;
	(void)gb;
	init_lcd_scale_lut();

	if (line >= GB_LCD_HEIGHT)
		return;

	const uint8_t lcd_line = gb_to_lcd_line[line];
	if (lcd_line == LCD_LINE_SKIP)
		return;

	while (__atomic_load_n(&lcd_line_busy, __ATOMIC_ACQUIRE))
		tight_loop_contents();

	cgb_pixels_ready = gb->cgb.cgbMode != 0;
	if (cgb_pixels_ready) {
		for (unsigned x = 0; x < LCD_WIDTH; x++)
			cgb_pixels_buffer[x] = gb->cgb.fixPalette[pixels[x] & 0x3F];
	} else {
		memcpy(pixels_buffer, pixels, LCD_WIDTH);
	}

	cmd.cmd  = CORE_CMD_LCD_LINE;
	cmd.data = lcd_line;

	__atomic_store_n(&lcd_line_busy, 1, __ATOMIC_RELEASE);
	multicore_fifo_push_blocking(cmd.full);
}

#endif /* ENABLE_LCD */

// ---------------------------------------------------------------------------
// main()
// ---------------------------------------------------------------------------
int main(void)
{
	static struct gb_s gb;
	enum gb_init_error_e ret;

	// Overclocked to 250mhz for stability and increased core voltage to attempt to prevent crashes
	{
		const unsigned vco  = 1500 * 1000 * 1000;
		const unsigned div1 = 6, div2 = 1;

		vreg_set_voltage(VREG_VOLTAGE_1_20);
		sleep_ms(2);
		set_sys_clock_pll(vco, div1, div2);
		sleep_ms(2);
	}

	stdio_init_all();
	time_init();
	putstdio("INIT: ");

	// -----------------------------------------------------------------------
	// Button GPIO
	// -----------------------------------------------------------------------
	const uint button_pins[] = {
		GPIO_W, GPIO_S, GPIO_A_BTN, GPIO_D,
		GPIO_I, GPIO_K, GPIO_J,     GPIO_L
	};
	for (int i = 0; i < (int)(sizeof(button_pins)/sizeof(button_pins[0])); i++) {
		gpio_set_function(button_pins[i], GPIO_FUNC_SIO);
		gpio_set_dir(button_pins[i], false);
		gpio_pull_up(button_pins[i]);
	}

	// -----------------------------------------------------------------------
	// SD CS — pull high BEFORE st7735_init so it can't corrupt the SPI bus
	// -----------------------------------------------------------------------
	#if ENABLE_SDCARD
	gpio_init(GPIO_SD_CS);
	gpio_set_dir(GPIO_SD_CS, GPIO_OUT);
	gpio_put(GPIO_SD_CS, 1);
	#endif

	// -----------------------------------------------------------------------
	// LCD init — st7735_init() handles SPI0 init, all LCD GPIO, and BL (GP17)
	// Do NOT call spi_init() again anywhere else.
	// -----------------------------------------------------------------------
	st7735_init();
	putstdio("LCD ");

	// -----------------------------------------------------------------------
	// Audio
	// -----------------------------------------------------------------------
	#if ENABLE_SOUND
	stream = malloc(AUDIO_BUFFER_SIZE_BYTES);
	assert(stream != NULL);
	memset(stream, 0, AUDIO_BUFFER_SIZE_BYTES);

	i2s_config_t i2s_config    = i2s_get_default_config();
	i2s_config.sample_freq      = AUDIO_SAMPLE_RATE;
	i2s_config.dma_trans_count  = AUDIO_SAMPLES;
	i2s_config.data_pin         = 9;
	i2s_config.clock_pin_base   = 10;
	i2s_volume(&i2s_config, 1);
	if (!i2s_init(&i2s_config))
		panic("I2S DMA buffer allocation failed");
	putstdio("AUDIO ");
	#endif

	// -----------------------------------------------------------------------
	// Main loop — re-enters after J+I returns to the ROM selector
	// -----------------------------------------------------------------------
	while (true)
	{
		bool save_on_exit = false;

		#if ENABLE_LCD && ENABLE_SDCARD
		rom_file_selector();
		#endif

		if (rom_load_incomplete) {
			printf("E ROM load was incomplete; select a ROM again\n");
			goto out;
		}
		if (rom_size == 0) {
			uint32_t detected_rom_size;
			if (!rom_size_from_code(rom[0x148], &detected_rom_size) ||
				rom[0x149] > 5) {
				printf("E no valid supported ROM is present in flash\n");
				goto out;
			}
			rom_size = detected_rom_size;
		}

		memcpy(rom_bank0, rom, sizeof(rom_bank0));

		ret = gb_init(&gb, &gb_rom_read, &gb_rom_read16, &gb_rom_read32,
					  &gb_cart_ram_read,
					  &gb_cart_ram_write, &gb_error, NULL);
		putstdio("GB ");

		if (ret != GB_INIT_NO_ERROR) {
			printf("Error: %d\n", ret);
			goto out;
		}

		{
			char rom_title[16];
			auto_assign_palette(palette, gb_colour_hash(&gb),
								gb_get_rom_name(&gb, rom_title));
			update_dmg_spi_palette();
		}

		#if ENABLE_LCD
		gb_init_lcd(&gb, &lcd_draw_line);
		#endif

		#if ENABLE_SDCARD
		// Load save RAM before core1 starts so SD and LCD don't race on SPI0.
		read_cart_ram_file(&gb);
		#endif

		// Restore SPI0 to full LCD speed after any SD access.
		spi_set_baudrate(SPI_TFT_PORT, 30000000);

		#if ENABLE_LCD
		putstdio("CORE1 ");
		multicore_launch_core1(main_core1);
		#endif

		#if ENABLE_SOUND
		audio_init();
		#endif

		putstdio("\n> ");
		uint_fast32_t frames     = 0;
		uint64_t      start_time = time_us_64();

		while (1)
		{
			gb_run_frame_dualfetch(&gb);

			frames++;

			#if ENABLE_SOUND
			if (!gb.direct.frame_skip) {
				audio_callback(NULL, stream, AUDIO_BUFFER_SIZE_BYTES);
				i2s_dma_write(&i2s_config, stream);
			}
			#endif

			// Save previous button state
			prev_joypad_bits.up     = gb.direct.joypad_bits.up;
			prev_joypad_bits.down   = gb.direct.joypad_bits.down;
			prev_joypad_bits.left   = gb.direct.joypad_bits.left;
			prev_joypad_bits.right  = gb.direct.joypad_bits.right;
			prev_joypad_bits.a      = gb.direct.joypad_bits.a;
			prev_joypad_bits.b      = gb.direct.joypad_bits.b;
			prev_joypad_bits.select = gb.direct.joypad_bits.select;
			prev_joypad_bits.start  = gb.direct.joypad_bits.start;

			// Read current button state
			// Active-low: gpio_get returns 0 when pressed.
			// GB joypad_bits: 0 = pressed, 1 = released — matches directly.
			const uint32_t gpio_state = gpio_get_all();
			gb.direct.joypad_bits.up     = button_is_released(gpio_state, GPIO_W);
			gb.direct.joypad_bits.down   = button_is_released(gpio_state, GPIO_S);
			gb.direct.joypad_bits.left   = button_is_released(gpio_state, GPIO_A_BTN);
			gb.direct.joypad_bits.right  = button_is_released(gpio_state, GPIO_D);
			gb.direct.joypad_bits.a      = button_is_released(gpio_state, GPIO_L);
			gb.direct.joypad_bits.b      = button_is_released(gpio_state, GPIO_K);
			gb.direct.joypad_bits.select = button_is_released(gpio_state, GPIO_J);
			gb.direct.joypad_bits.start  = button_is_released(gpio_state, GPIO_I);

			// Hotkeys: J (SELECT) held + another button
			if (!gb.direct.joypad_bits.select)
			{
				#if ENABLE_SOUND
				// J+W: volume up
				if (!gb.direct.joypad_bits.up && prev_joypad_bits.up)
					i2s_increase_volume(&i2s_config);
				// J+S: volume down
				if (!gb.direct.joypad_bits.down && prev_joypad_bits.down)
					i2s_decrease_volume(&i2s_config);
				#endif
				// J+D: next palette
				if (!gb.direct.joypad_bits.right && prev_joypad_bits.right) {
					if (manual_palette_selected < 12) {
						manual_palette_selected++;
						manual_assign_palette(palette, manual_palette_selected);
						update_dmg_spi_palette();
					}
				}
				// J+A: previous palette
				if (!gb.direct.joypad_bits.left && prev_joypad_bits.left) {
					if (manual_palette_selected > 0) {
						manual_palette_selected--;
						manual_assign_palette(palette, manual_palette_selected);
						update_dmg_spi_palette();
					}
				}
				// J+I: save and return to ROM selector
				if (!gb.direct.joypad_bits.start && prev_joypad_bits.start) {
					save_on_exit = true;
					goto out;
				}
				// J+L: toggle fast-forward
				if (!gb.direct.joypad_bits.a && prev_joypad_bits.a) {
					gb.direct.frame_skip = !gb.direct.frame_skip;
					printf("frame_skip=%d\n", gb.direct.frame_skip);
				}
			}

			// USB serial debug
			int input = getchar_timeout_us(0);
			if (input == PICO_ERROR_TIMEOUT)
				continue;

			switch (input) {
				case 'i': gb.direct.interlace  = !gb.direct.interlace;  break;
				case 'f': gb.direct.frame_skip = !gb.direct.frame_skip; break;
				case 'b': {
					uint64_t end  = time_us_64();
					uint32_t diff = (uint32_t)(end - start_time);
					uint32_t fps  = (uint32_t)(((uint64_t)frames * 1000000) / diff);
					printf("Frames:%u Time:%lu us FPS:%lu\n", frames, diff, fps);
					stdio_flush();
					frames = 0;
					start_time = time_us_64();
					break;
				}
				case '\n': case '\r': gb.direct.joypad_bits.start  = 0; break;
				case '\b':            gb.direct.joypad_bits.select = 0; break;
				case '8': gb.direct.joypad_bits.up    = 0; break;
				case '2': gb.direct.joypad_bits.down  = 0; break;
				case '4': gb.direct.joypad_bits.left  = 0; break;
				case '6': gb.direct.joypad_bits.right = 0; break;
				case 'z': case 'w': gb.direct.joypad_bits.a = 0; break;
				case 'x':           gb.direct.joypad_bits.b = 0; break;
				case 'q': goto out;
				default:  break;
			}
		}

		out:
		puts("\nEmulation Ended");
		multicore_reset_core1();
		#if ENABLE_SDCARD
		if (save_on_exit) {
			write_cart_ram_file(&gb);
		}
		#endif

	} /* outer while */
}
