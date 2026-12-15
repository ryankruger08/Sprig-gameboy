#define ENABLE_LCD 1
#define ENABLE_SOUND 1
#define WALNUT_GB_HIGH_LCD_ACCURACY 0

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define strcasecmp _stricmp
#define mkdir(path, mode) _mkdir(path)
#ifndef PATH_MAX
#define PATH_MAX MAX_PATH
#endif
#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)
#endif
#else
#include <dirent.h>
#include <strings.h>
#endif

#include <SDL.h>

#include "gbcolors.h"
#include "minigb_apu.h"
#include "walnut_cgb.h"

#define LCD_WIDTH 160
#define LCD_HEIGHT 144
#define MAX_ROM_SIZE (1024u * 1024u)
#define CART_RAM_CAPACITY 0x20000u
#define MENU_VISIBLE_ROWS 14
#define MENU_ROW_HEIGHT 8
#define AUDIO_QUEUE_LIMIT (AUDIO_BUFFER_SIZE_BYTES * 4u)

enum app_screen {
	SCREEN_ROM_MENU,
	SCREEN_CONTROLLER_TEST,
	SCREEN_GAME
};

static struct gb_s gb;
static enum app_screen screen = SCREEN_ROM_MENU;
static SDL_Window *window;
static SDL_Renderer *renderer;
static SDL_Texture *game_texture;
static SDL_AudioDeviceID audio_device;
static uint16_t game_pixels[LCD_WIDTH * LCD_HEIGHT];
static palette_t dmg_palette;
static uint8_t *rom_data;
static size_t rom_length;
static uint8_t cart_ram[CART_RAM_CAPACITY];
static size_t cart_ram_size;
static char save_path[PATH_MAX];
static char sd_folder[PATH_MAX] = "sdcard";
static char **rom_paths;
static size_t rom_count;
static size_t rom_capacity;
static size_t selected_rom;
static size_t first_visible_rom;
static bool running = true;
static char status_message[160];
static double measured_fps;
static uint32_t measured_load_percent;

static uint16_t menu_glyph_bits(char c)
{
#define GLYPH(r0, r1, r2, r3, r4) \
	((uint16_t)(((r0) << 12) | ((r1) << 9) | ((r2) << 6) | ((r3) << 3) | (r4)))
	switch ((char)toupper((unsigned char)c)) {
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
		case 'R': return GLYPH(6, 5, 6, 5, 5);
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
		case ':': return GLYPH(0, 2, 0, 2, 0);
		case '/': return GLYPH(1, 1, 2, 4, 4);
		case ' ': return GLYPH(0, 0, 0, 0, 0);
		default: return GLYPH(7, 1, 2, 0, 2);
	}
#undef GLYPH
}

static void draw_text(int x, int y, const char *text, SDL_Color colour)
{
	SDL_SetRenderDrawColor(renderer, colour.r, colour.g, colour.b, colour.a);
	for (size_t i = 0; text[i] && x + (int)i * 4 < LCD_WIDTH; i++) {
		const uint16_t glyph = menu_glyph_bits(text[i]);
		for (int row = 0; row < 5; row++) {
			for (int col = 0; col < 3; col++) {
				const unsigned bit = 14u - (unsigned)(row * 3 + col);
				if ((glyph >> bit) & 1u) {
					SDL_Rect pixel = { x + (int)i * 4 + col, y + row, 1, 1 };
					SDL_RenderFillRect(renderer, &pixel);
				}
			}
		}
	}
}

static void draw_menu_row(int row, const char *text, bool selected)
{
	const SDL_Color bg = selected ?
		(SDL_Color){ 176, 32, 32, 255 } : (SDL_Color){ 244, 244, 236, 255 };
	const SDL_Color fg = selected ?
		(SDL_Color){ 255, 255, 255, 255 } : (SDL_Color){ 24, 24, 24, 255 };
	SDL_Rect rect = { 0, row * MENU_ROW_HEIGHT, LCD_WIDTH, MENU_ROW_HEIGHT - 1 };
	SDL_SetRenderDrawColor(renderer, bg.r, bg.g, bg.b, bg.a);
	SDL_RenderFillRect(renderer, &rect);
	draw_text(2, row * MENU_ROW_HEIGHT + 1, text, fg);
}

static void render_rom_menu(void)
{
	char label[PATH_MAX];
	SDL_SetRenderDrawColor(renderer, 18, 30, 42, 255);
	SDL_RenderClear(renderer);
	draw_menu_row(0, "SPRIG PC ROM SELECT", false);

	if (rom_count == 0) {
		draw_text(4, 24, "NO GB OR GBC ROMS", (SDL_Color){ 255, 255, 255, 255 });
		draw_text(4, 34, "COPY ROMS INTO SD FOLDER", (SDL_Color){ 255, 255, 255, 255 });
	} else {
		for (size_t row = 0; row < MENU_VISIBLE_ROWS; row++) {
			const size_t index = first_visible_rom + row;
			if (index >= rom_count)
				break;
			const char *base = strrchr(rom_paths[index], '/');
			base = base ? base + 1 : rom_paths[index];
			snprintf(label, sizeof(label), "%s", base);
			draw_menu_row((int)row + 1, label, index == selected_rom);
		}
	}

	draw_menu_row(15, status_message[0] ? status_message : "W S MOVE I PLAY J TEST",
				  false);
	SDL_RenderPresent(renderer);
}

static bool key_down(SDL_Scancode key)
{
	const Uint8 *keys = SDL_GetKeyboardState(NULL);
	return keys[key] != 0;
}

static void render_controller_test(void)
{
	static const struct {
		const char *label;
		SDL_Scancode key;
		SDL_Scancode alternate;
	} buttons[] = {
		{ "UP W", SDL_SCANCODE_W, SDL_SCANCODE_UP },
		{ "DOWN S", SDL_SCANCODE_S, SDL_SCANCODE_DOWN },
		{ "LEFT A", SDL_SCANCODE_A, SDL_SCANCODE_LEFT },
		{ "RIGHT D", SDL_SCANCODE_D, SDL_SCANCODE_RIGHT },
		{ "START I", SDL_SCANCODE_I, SDL_SCANCODE_RETURN },
		{ "SELECT J", SDL_SCANCODE_J, SDL_SCANCODE_BACKSPACE },
		{ "BUTTON B K", SDL_SCANCODE_K, SDL_SCANCODE_X },
		{ "BUTTON A L", SDL_SCANCODE_L, SDL_SCANCODE_Z },
	};
	SDL_SetRenderDrawColor(renderer, 18, 30, 42, 255);
	SDL_RenderClear(renderer);
	draw_menu_row(0, "CONTROLLER TEST", false);
	for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
		char line[40];
		const bool pressed = key_down(buttons[i].key) ||
			key_down(buttons[i].alternate);
		snprintf(line, sizeof(line), "%s: %s", buttons[i].label,
				 pressed ? "PRESSED" : "RELEASED");
		draw_text(4, 12 + (int)i * 13, line,
				  pressed ? (SDL_Color){ 100, 255, 120, 255 } :
				  (SDL_Color){ 255, 255, 255, 255 });
	}
	draw_text(4, 136, "ESC OR I J TO RETURN",
			  (SDL_Color){ 255, 255, 255, 255 });
	SDL_RenderPresent(renderer);
}

static void lcd_draw_line(struct gb_s *context, const uint8_t *pixels,
						  const uint_fast8_t line)
{
	if (line >= LCD_HEIGHT)
		return;

	uint16_t *dst = game_pixels + (size_t)line * LCD_WIDTH;
	if (context->cgb.cgbMode) {
		for (unsigned x = 0; x < LCD_WIDTH; x++)
			dst[x] = context->cgb.fixPalette[pixels[x] & 0x3F];
	} else {
		for (unsigned x = 0; x < LCD_WIDTH; x++) {
			const uint8_t pixel = pixels[x];
			dst[x] = dmg_palette[(pixel & LCD_PALETTE_ALL) >> 4][pixel & 3];
		}
	}
}

static void render_game(void)
{
	SDL_UpdateTexture(game_texture, NULL, game_pixels,
					  LCD_WIDTH * (int)sizeof(game_pixels[0]));
	SDL_RenderClear(renderer);
	SDL_RenderCopy(renderer, game_texture, NULL, NULL);
	SDL_RenderPresent(renderer);
}

static bool is_rom_file(const char *name)
{
	const char *extension = strrchr(name, '.');
	return extension &&
		(strcasecmp(extension, ".gb") == 0 || strcasecmp(extension, ".gbc") == 0);
}

static int compare_paths(const void *left, const void *right)
{
	const char *const *a = left;
	const char *const *b = right;
	return strcasecmp(*a, *b);
}

static bool scan_sd_folder(void)
{
#ifdef _WIN32
	char pattern[PATH_MAX];
	const size_t folder_len = strlen(sd_folder);
	const bool has_separator = folder_len > 0 &&
		(sd_folder[folder_len - 1] == '/' || sd_folder[folder_len - 1] == '\\');
	const int pattern_len = snprintf(pattern, sizeof(pattern), "%s%s*",
									 sd_folder, has_separator ? "" : "\\");
	if (pattern_len < 0 || (size_t)pattern_len >= sizeof(pattern))
		return false;
	WIN32_FIND_DATAA entry;
	HANDLE handle = FindFirstFileA(pattern, &entry);
	if (handle == INVALID_HANDLE_VALUE)
		return false;
	do {
		if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
			is_rom_file(entry.cFileName)) {
			const size_t needed = folder_len + strlen(entry.cFileName) + 2;
			char *path = malloc(needed);
			if (!path) {
				FindClose(handle);
				return false;
			}
			const bool has_separator = folder_len > 0 &&
				(sd_folder[folder_len - 1] == '/' ||
				 sd_folder[folder_len - 1] == '\\');
			snprintf(path, needed, "%s%s%s", sd_folder,
					 has_separator ? "" : "\\", entry.cFileName);
			if (rom_count == rom_capacity) {
				const size_t next_capacity = rom_capacity ? rom_capacity * 2 : 16;
				char **next_paths = realloc(rom_paths,
											next_capacity * sizeof(*rom_paths));
				if (!next_paths) {
					free(path);
					FindClose(handle);
					return false;
				}
				rom_paths = next_paths;
				rom_capacity = next_capacity;
			}
			rom_paths[rom_count++] = path;
		}
	} while (FindNextFileA(handle, &entry));
	const DWORD find_error = GetLastError();
	FindClose(handle);
	if (find_error != ERROR_NO_MORE_FILES)
		return false;
#else
	DIR *dir = opendir(sd_folder);
	if (!dir)
		return false;

	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (!is_rom_file(entry->d_name))
			continue;
		if (rom_count == rom_capacity) {
			const size_t next_capacity = rom_capacity ? rom_capacity * 2 : 16;
			char **next_paths = realloc(rom_paths,
										next_capacity * sizeof(*rom_paths));
			if (!next_paths) {
				closedir(dir);
				return false;
			}
			rom_paths = next_paths;
			rom_capacity = next_capacity;
		}
		const size_t needed = strlen(sd_folder) + strlen(entry->d_name) + 2;
		char *path = malloc(needed);
		if (!path) {
			closedir(dir);
			return false;
		}
		snprintf(path, needed, "%s/%s", sd_folder, entry->d_name);
		struct stat info;
		if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
			free(path);
			continue;
		}
		rom_paths[rom_count++] = path;
	}
	closedir(dir);
#endif
	if (rom_count > 1)
		qsort(rom_paths, rom_count, sizeof(*rom_paths), compare_paths);
	return true;
}

static bool rom_read_file(const char *path)
{
	FILE *file = fopen(path, "rb");
	if (!file) {
		snprintf(status_message, sizeof(status_message), "Cannot open ROM: %s", path);
		return false;
	}
	if (fseek(file, 0, SEEK_END) != 0) {
		fclose(file);
		snprintf(status_message, sizeof(status_message), "Cannot seek ROM: %s", path);
		return false;
	}
	const long file_length = ftell(file);
	if (file_length < 0 || (unsigned long)file_length > MAX_ROM_SIZE ||
		file_length < 0x150) {
		fclose(file);
		snprintf(status_message, sizeof(status_message),
				 "ROM must be between 336 bytes and 1 MiB");
		return false;
	}
	rewind(file);
	uint8_t *data = malloc((size_t)file_length);
	if (!data) {
		fclose(file);
		snprintf(status_message, sizeof(status_message), "Out of memory loading ROM");
		return false;
	}
	const size_t bytes_read = fread(data, 1, (size_t)file_length, file);
	fclose(file);
	if (bytes_read != (size_t)file_length) {
		free(data);
		snprintf(status_message, sizeof(status_message), "Short read loading ROM");
		return false;
	}

	const uint8_t rom_code = data[0x148];
	const uint8_t ram_code = data[0x149];
	if (rom_code > 5 || ram_code > 5) {
		free(data);
		snprintf(status_message, sizeof(status_message),
				 "ROM size or RAM size is unsupported by Sprig");
		return false;
	}
	const size_t expected_size = (size_t)0x8000 << rom_code;
	if ((size_t)file_length < expected_size) {
		free(data);
		snprintf(status_message, sizeof(status_message),
				 "ROM is shorter than its header declares");
		return false;
	}
	free(rom_data);
	rom_data = data;
	rom_length = bytes_read;
	return true;
}

static uint8_t rom_read(struct gb_s *context, const uint_fast32_t address)
{
	(void)context;
	return address < rom_length ? rom_data[address] : UINT8_MAX;
}

static uint16_t rom_read16(struct gb_s *context, const uint_fast32_t address)
{
	if (address > rom_length || rom_length - address < sizeof(uint16_t))
		return UINT16_MAX;
	return (uint16_t)rom_read(context, address) |
		((uint16_t)rom_read(context, address + 1) << 8);
}

static uint32_t rom_read32(struct gb_s *context, const uint_fast32_t address)
{
	if (address > rom_length || rom_length - address < sizeof(uint32_t))
		return UINT32_MAX;
	return (uint32_t)rom_read(context, address) |
		((uint32_t)rom_read(context, address + 1) << 8) |
		((uint32_t)rom_read(context, address + 2) << 16) |
		((uint32_t)rom_read(context, address + 3) << 24);
}

static uint8_t cart_ram_read(struct gb_s *context, const uint_fast32_t address)
{
	(void)context;
	return address < CART_RAM_CAPACITY ? cart_ram[address] : UINT8_MAX;
}

static void cart_ram_write(struct gb_s *context, const uint_fast32_t address,
						   const uint8_t value)
{
	(void)context;
	if (address < CART_RAM_CAPACITY)
		cart_ram[address] = value;
}

static void gb_error(struct gb_s *context, const enum gb_error_e error,
					 const uint16_t address)
{
	(void)context;
	fprintf(stderr, "Game Boy core error %d at 0x%04X\n", error, address);
}

static bool make_save_path(const char *rom_path)
{
	const size_t path_len = strlen(rom_path);
	const char *slash = strrchr(rom_path, '/');
	const char *backslash = strrchr(rom_path, '\\');
	if (backslash && (!slash || backslash > slash))
		slash = backslash;
	const char *dot = strrchr(rom_path, '.');
	const size_t stem_len = dot && (!slash || dot > slash) ?
		(size_t)(dot - rom_path) : path_len;
	if (stem_len + sizeof(".sav") > sizeof(save_path))
		return false;
	memcpy(save_path, rom_path, stem_len);
	memcpy(save_path + stem_len, ".sav", sizeof(".sav"));
	return true;
}

static void load_save(void)
{
	memset(cart_ram, 0xFF, sizeof(cart_ram));
	if (cart_ram_size == 0)
		return;

	FILE *file = fopen(save_path, "rb");
	if (!file)
		return;
	const size_t read = fread(cart_ram, 1, cart_ram_size, file);
	if (ferror(file))
		fprintf(stderr, "Could not fully read save file: %s\n", save_path);
	fclose(file);
	(void)read;
}

static bool save_game(void)
{
	if (screen != SCREEN_GAME || cart_ram_size == 0)
		return true;
	FILE *file = fopen(save_path, "wb");
	if (!file) {
		fprintf(stderr, "Could not write save file %s: %s\n",
				save_path, strerror(errno));
		return false;
	}
	const size_t written = fwrite(cart_ram, 1, cart_ram_size, file);
	const bool write_ok = written == cart_ram_size;
	const bool close_ok = fclose(file) == 0;
	const bool ok = write_ok && close_ok;
	if (!ok)
		fprintf(stderr, "Could not completely write save file %s\n", save_path);
	return ok;
}

static bool start_game(void)
{
	status_message[0] = '\0';
	if (selected_rom >= rom_count)
		return false;
	if (!rom_read_file(rom_paths[selected_rom]))
		return false;

	enum gb_init_error_e result = gb_init(&gb, rom_read, rom_read16, rom_read32,
										 cart_ram_read, cart_ram_write, gb_error, NULL);
	if (result != GB_INIT_NO_ERROR) {
		snprintf(status_message, sizeof(status_message),
				 "Game Boy core rejected ROM (error %d)", result);
		return false;
	}

	size_t required_ram;
	if (gb_get_save_size_s(&gb, &required_ram) != 0 ||
		required_ram > sizeof(cart_ram)) {
		snprintf(status_message, sizeof(status_message), "Unsupported cartridge RAM size");
		return false;
	}
	cart_ram_size = required_ram;
	if (!make_save_path(rom_paths[selected_rom])) {
		snprintf(status_message, sizeof(status_message), "Save path is too long");
		return false;
	}
	load_save();

	char title[16];
	auto_assign_palette(dmg_palette, gb_colour_hash(&gb),
						gb_get_rom_name(&gb, title));
	gb_init_lcd(&gb, lcd_draw_line);
	memset(game_pixels, 0xFF, sizeof(game_pixels));
	audio_init();
	SDL_ClearQueuedAudio(audio_device);
	screen = SCREEN_GAME;
	return true;
}

static void update_joypad(void)
{
	gb.direct.joypad_bits.up = !(key_down(SDL_SCANCODE_W) || key_down(SDL_SCANCODE_UP));
	gb.direct.joypad_bits.down = !(key_down(SDL_SCANCODE_S) || key_down(SDL_SCANCODE_DOWN));
	gb.direct.joypad_bits.left = !(key_down(SDL_SCANCODE_A) || key_down(SDL_SCANCODE_LEFT));
	gb.direct.joypad_bits.right = !(key_down(SDL_SCANCODE_D) || key_down(SDL_SCANCODE_RIGHT));
	gb.direct.joypad_bits.start = !(key_down(SDL_SCANCODE_I) || key_down(SDL_SCANCODE_RETURN));
	gb.direct.joypad_bits.select =
		!(key_down(SDL_SCANCODE_J) || key_down(SDL_SCANCODE_BACKSPACE));
	gb.direct.joypad_bits.b = !(key_down(SDL_SCANCODE_K) || key_down(SDL_SCANCODE_X));
	gb.direct.joypad_bits.a = !(key_down(SDL_SCANCODE_L) || key_down(SDL_SCANCODE_Z));
}

static void handle_keydown(SDL_Keycode key)
{
	if (screen == SCREEN_ROM_MENU) {
		if (key == SDLK_ESCAPE) {
			running = false;
		} else if (key == SDLK_j) {
			screen = SCREEN_CONTROLLER_TEST;
		} else if (key == SDLK_UP || key == SDLK_w) {
			if (selected_rom > 0)
				selected_rom--;
		} else if (key == SDLK_DOWN || key == SDLK_s) {
			if (selected_rom + 1 < rom_count)
				selected_rom++;
		} else if (key == SDLK_RETURN || key == SDLK_i) {
			if (!start_game() && status_message[0])
				fprintf(stderr, "%s\n", status_message);
		}
		if (selected_rom < first_visible_rom)
			first_visible_rom = selected_rom;
		if (selected_rom >= first_visible_rom + MENU_VISIBLE_ROWS)
			first_visible_rom = selected_rom - MENU_VISIBLE_ROWS + 1;
	} else if (screen == SCREEN_CONTROLLER_TEST) {
		if (key == SDLK_ESCAPE ||
			(key_down(SDL_SCANCODE_I) && key_down(SDL_SCANCODE_J)))
			screen = SCREEN_ROM_MENU;
	} else if (screen == SCREEN_GAME && key == SDLK_ESCAPE) {
		if (save_game())
			screen = SCREEN_ROM_MENU;
	}
}

static void pace_frame(double *deadline, const double frame_ticks,
					   const uint64_t frequency)
{
	*deadline += frame_ticks;
	uint64_t now = SDL_GetPerformanceCounter();
	if ((double)now > *deadline + frame_ticks) {
		*deadline = (double)now;
		return;
	}
	while ((double)now < *deadline) {
		const double remaining_ms = (*deadline - (double)now) * 1000.0 /
			(double)frequency;
		if (remaining_ms > 2.0)
			SDL_Delay((Uint32)(remaining_ms - 1.0));
		else
			SDL_Delay(1);
		now = SDL_GetPerformanceCounter();
	}
}

int main(int argc, char **argv)
{
	if (argc > 2) {
		fprintf(stderr, "Usage: %s [sd-card-folder]\n", argv[0]);
		return EXIT_FAILURE;
	}
	if (argc == 2) {
		if (strlen(argv[1]) >= sizeof(sd_folder)) {
			fprintf(stderr, "SD-card folder path is too long\n");
			return EXIT_FAILURE;
		}
		strcpy(sd_folder, argv[1]);
	}
	struct stat folder_info;
	if (stat(sd_folder, &folder_info) != 0) {
#ifdef _WIN32
		const int create_result = mkdir(sd_folder, 0);
#else
		const int create_result = mkdir(sd_folder, 0755);
#endif
		if (create_result != 0) {
			fprintf(stderr, "Cannot create SD-card folder %s: %s\n",
					sd_folder, strerror(errno));
			return EXIT_FAILURE;
		}
	} else if (!S_ISDIR(folder_info.st_mode)) {
		fprintf(stderr, "SD-card path is not a folder: %s\n", sd_folder);
		return EXIT_FAILURE;
	}
	if (!scan_sd_folder()) {
		fprintf(stderr, "Cannot scan SD-card folder %s: %s\n",
				sd_folder, strerror(errno));
		return EXIT_FAILURE;
	}

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
		fprintf(stderr, "SDL initialization failed: %s\n", SDL_GetError());
		return EXIT_FAILURE;
	}
	SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
	window = SDL_CreateWindow("Sprig Desktop", SDL_WINDOWPOS_CENTERED,
							 SDL_WINDOWPOS_CENTERED, LCD_WIDTH * 4, LCD_HEIGHT * 4,
							 SDL_WINDOW_RESIZABLE);
	if (!window) {
		fprintf(stderr, "Could not create window: %s\n", SDL_GetError());
		SDL_Quit();
		return EXIT_FAILURE;
	}
	renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
	if (!renderer)
		renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
	if (!renderer || SDL_RenderSetLogicalSize(renderer, LCD_WIDTH, LCD_HEIGHT) != 0) {
		fprintf(stderr, "Could not create renderer: %s\n", SDL_GetError());
		SDL_DestroyWindow(window);
		SDL_Quit();
		return EXIT_FAILURE;
	}
	game_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB565,
									 SDL_TEXTUREACCESS_STREAMING,
									 LCD_WIDTH, LCD_HEIGHT);
	if (!game_texture) {
		fprintf(stderr, "Could not create screen texture: %s\n", SDL_GetError());
		SDL_DestroyRenderer(renderer);
		SDL_DestroyWindow(window);
		SDL_Quit();
		return EXIT_FAILURE;
	}

	SDL_AudioSpec desired = { 0 };
	desired.freq = AUDIO_SAMPLE_RATE;
	desired.format = AUDIO_S16SYS;
	desired.channels = 2;
	desired.samples = 1024;
	audio_device = SDL_OpenAudioDevice(NULL, 0, &desired, NULL, 0);
	if (!audio_device) {
		fprintf(stderr, "Could not open audio device: %s\n", SDL_GetError());
		SDL_DestroyTexture(game_texture);
		SDL_DestroyRenderer(renderer);
		SDL_DestroyWindow(window);
		SDL_Quit();
		return EXIT_FAILURE;
	}
	SDL_PauseAudioDevice(audio_device, 0);

	const uint64_t frequency = SDL_GetPerformanceFrequency();
	const double frame_ticks = (double)frequency / VERTICAL_SYNC;
	double frame_deadline = (double)SDL_GetPerformanceCounter();
	uint64_t stats_start = SDL_GetPerformanceCounter();
	uint32_t frames_in_period = 0;
	int previous_screen = -1;

	while (running) {
		SDL_Event event;
		while (SDL_PollEvent(&event)) {
			if (event.type == SDL_QUIT) {
				if (screen == SCREEN_GAME)
					save_game();
				screen = SCREEN_ROM_MENU;
				running = false;
			} else if (event.type == SDL_KEYDOWN && !event.key.repeat) {
				handle_keydown(event.key.keysym.sym);
			}
		}
		if (!running)
			break;

		if (screen == SCREEN_GAME) {
			update_joypad();
			gb_run_frame_dualfetch(&gb);
			int16_t audio_buffer[AUDIO_SAMPLES * 2];
			audio_callback(NULL, audio_buffer, sizeof(audio_buffer));
			if (SDL_GetQueuedAudioSize(audio_device) > AUDIO_QUEUE_LIMIT)
				SDL_ClearQueuedAudio(audio_device);
			if (SDL_QueueAudio(audio_device, audio_buffer, sizeof(audio_buffer)) != 0)
				fprintf(stderr, "Could not queue audio: %s\n", SDL_GetError());
			render_game();
			frames_in_period++;

			const uint64_t now = SDL_GetPerformanceCounter();
			const uint64_t elapsed = now - stats_start;
			if (elapsed >= frequency) {
				measured_fps = (double)frames_in_period * frequency / elapsed;
				measured_load_percent = (uint32_t)(measured_fps * 100.0 / VERTICAL_SYNC);
				char title[128];
				snprintf(title, sizeof(title),
						 "Sprig Desktop - %.1f PC FPS / 59.7 target (%u%%)",
						 measured_fps, measured_load_percent);
				SDL_SetWindowTitle(window, title);
				frames_in_period = 0;
				stats_start = now;
			}
			pace_frame(&frame_deadline, frame_ticks, frequency);
		} else {
			if (screen == SCREEN_ROM_MENU)
				render_rom_menu();
			else
				render_controller_test();
			if (previous_screen == SCREEN_GAME) {
				SDL_ClearQueuedAudio(audio_device);
				previous_screen = (int)screen;
			} else if (previous_screen != (int)screen) {
				previous_screen = (int)screen;
			}
			SDL_Delay(16);
		}
	}

	if (screen == SCREEN_GAME)
		save_game();
	SDL_CloseAudioDevice(audio_device);
	SDL_DestroyTexture(game_texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	for (size_t i = 0; i < rom_count; i++)
		free(rom_paths[i]);
	free(rom_paths);
	free(rom_data);
	return EXIT_SUCCESS;
}
