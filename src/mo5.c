#include <string.h>
#include "clk.h"
#include "mo5.h"
#include "mo5rom.h"

#define _MO5_FREQUENCY (1000000)
#define _MO5_TAPE_DRIVE_CONNECTED (0x80)

#ifndef EMU_ASSERT
    #include <assert.h>
    #define EMU_ASSERT(c) assert(c)
#endif

static uint32_t _mo5_palette[256] = {
    0xFF000000, 0xFF0000F0, 0xFF00F000, 0xFF00F0F0, 0xFFF00000, 0xFFF000F0,
    0xFFF0F000, 0xFFF0F0F0, 0xFF636363, 0xFF6363F0, 0xFF63F063, 0xFF63F0F0,
    0xFFF06300, 0xFFF063F0, 0xFFF0F063, 0xFF0063F0,
};

static inline void _mo5_videoram(mo5_t *mo5) {
  mo5->mem.video = mo5->mem.ram + ((mo5->mem.port[0] & 1) << 13);
  mo5->display.border_color = (mo5->mem.port[0] >> 1) & 0x0f;
}

static void _mo5_rombank(mo5_t *mo5) {
  if ((mo5->cartridge.flags & 4) == 0) {
    mo5->mem.rom_bank = mo5rom;
    mo5->mem.rom_bank_size = 0x4000;
    mo5->mem.rom_bank_offset = -0xc000;
    return;
  }
  mo5->mem.rom_bank = mo5->mem.cartridge;
  mo5->mem.rom_bank_size = sizeof(mo5->mem.cartridge);
  mo5->mem.rom_bank_offset = -0xb000 + ((mo5->cartridge.flags & 0x03) << 14);
  if ((mo5->cartridge.type == 2) && (mo5->cartridge.flags & 0x10))
    mo5->mem.rom_bank_offset += 0x10000;
}

static inline uint8_t *_mo5_rombank_ptr(mo5_t *mo5, uint16_t address) {
  const int idx = (int)address + mo5->mem.rom_bank_offset;
  if ((idx < 0) || ((size_t)idx >= mo5->mem.rom_bank_size)) {
    return NULL;
  }
  return &mo5->mem.rom_bank[idx];
}

// soft reset method ("reinit prog" button on original MO5)
void mo5_prog_init(mo5_t *mo5) {
  int16_t Mgetw(uint16_t a);

  mo5->input.joys_position.value = 0xff; // center joysticks
  mo5->input.joy_action = 0xc0;   // buttons released
  mo5->cartridge.flags &= 0xec;
  mo5->mem.sound = 0;
  _mo5_videoram(mo5);
  _mo5_rombank(mo5);

  m6809_reset(&mo5->cpu);
}

void mo5_reset(mo5_t *mo5) {
  mo5->display.line_cycle = 0;
  mo5->display.line_number = 0;
  for (size_t i = 0; i < sizeof(mo5->mem.ram); i++)
    mo5->mem.ram[i] = -((i & 0x80) >> 7);
  for (size_t i = 0; i < sizeof(mo5->mem.port); i++)
    mo5->mem.port[i] = 0;
  for (size_t i = 0; i < sizeof(mo5->mem.cartridge); i++)
    mo5->mem.cartridge[i] = 0;

  mo5_prog_init(mo5);
}

static void _mo5_screen_draw_border(mo5_t *mo5) {
  const uint8_t bc = mo5->display.border_color;
  uint8_t *pixels = mo5->display.screen;

  // draw top/bottom borders
  for (size_t y = 0; y < 8; y++) {
    memset(&pixels[y * SCREEN_WIDTH], bc, SCREEN_WIDTH);
    memset(&pixels[(SCREEN_HEIGHT - 8 + y) * SCREEN_WIDTH], bc, SCREEN_WIDTH);
  }

  // draw left/right borders
  for (size_t y = 0; y < SCREEN_HEIGHT - 16; y++) {
    memset(&pixels[(y + 8) * SCREEN_WIDTH], bc, 8);
    memset(&pixels[(y + 9) * SCREEN_WIDTH - 8], bc, 8);
  }
}

static uint8_t _mo5_video_shape(mo5_t *mo5, int line) {
  return mo5->mem.ram[0x2000 | line];
}

static uint8_t _mo5_video_color(mo5_t *mo5, int line) {
  return mo5->mem.ram[line];
}

static void _mo5_screen_draw(mo5_t *mo5) {
  _mo5_screen_draw_border(mo5);

  int i = 0;
  uint8_t *pixels = mo5->display.screen;
  for (int y = 0; y < 200; y++) {
    int offset = (y + 8) * SCREEN_WIDTH + 8;

    for (int xx = 0; xx < 40; xx++) {
      const uint8_t col = _mo5_video_color(mo5, i);
      uint8_t c1 = col & 0x0F;
      uint8_t c2 = col >> 4;
      EMU_ASSERT(c1 >= 0);
      EMU_ASSERT(c1 < 16);

      const uint8_t pt = _mo5_video_shape(mo5, i);
      uint8_t shift = 0x80;
      for (int s = 0; s < 8; s++) {
        pixels[xx * 8 + s + offset] = (shift & pt) ? c2 : c1;
        shift >>= 1;
      }
      i++;
    }
  }
}

static void _mo5_diskerror(mo5_t *mo5, int n) {
  mo5->cpu.mputc(0x204e, n - 1); // erreur 53 = erreur entree/sortie
  mo5->cpu.cc |= 0x01;           // indicateur d'erreur
}

static inline bool _mo5_tape_advance(mo5_t *sys) {
  if (sys->tape.pos < (int)sys->tape.size) {
    sys->tape.pos++;
  }
  return (sys->tape.pos >= 0) && ((size_t)sys->tape.pos < sys->tape.size);
}

static void _mo5_read_tape_byte(mo5_t *sys) {
  if (_mo5_tape_advance(sys)) {
    sys->cpu.a = (int8_t)sys->tape.buf[sys->tape.pos];
  } else {
    sys->cpu.a = (int8_t)0xFF;
  }
  sys->cpu.mputc(0x2045, 0);
  sys->tape.bit = 0;
}

static void _mo5_read_tape_bit(mo5_t *sys) {
  // need to read 1 byte ?
  if (sys->tape.bit == 0) {
    sys->tape.bit = 0x80;
    _mo5_tape_advance(sys);
  }

  uint8_t byte = (uint8_t)((uint8_t)sys->cpu.mgetc(0x2045) << 1);
  if (((size_t)sys->tape.pos < sys->tape.size) &&
      ((sys->tape.buf[sys->tape.pos] & sys->tape.bit) != 0)) {
    byte |= 0x01;
    sys->cpu.a = (int8_t)0xFF;
  } else {
    sys->cpu.a = 0;
  }
  // positionne l'octet dans la page 0 du moniteur
  sys->cpu.mputc(0x2045, byte);

  sys->tape.bit = sys->tape.bit >> 1;
}

static void _mo5_read_sector(mo5_t *mo5) {
  // if(controller == 0) Warning(M_DSK_NOTSELECTED);
  // erreur 71=lecteur non prêt
  if (!mo5->disk.size) {
    _mo5_diskerror(mo5, 71);
    return;
  }
  int u = (uint8_t)mo5_mem_read(mo5, 0x2049);
  if (u > 03) {
    _mo5_diskerror(mo5, 53);
    return;
  }
  int p = (uint8_t)mo5_mem_read(mo5, 0x204a);
  if (p != 0) {
    _mo5_diskerror(mo5, 53);
    return;
  }
  p = (uint8_t)mo5_mem_read(mo5, 0x204b);
  if (p > 79) {
    _mo5_diskerror(mo5, 53);
    return;
  }
  int s = (uint8_t)mo5_mem_read(mo5, 0x204c);
  if ((s == 0) || (s > 16)) {
    _mo5_diskerror(mo5, 53);
    return;
  }
  s += 16 * p + 1280 * u;
  if (((size_t)s << 8) > mo5->disk.size) {
    _mo5_diskerror(mo5, 53);
    return;
  }
  uint16_t address =
      (uint16_t)(((uint16_t)(uint8_t)mo5_mem_read(mo5, 0x204f) << 8) |
                 (uint8_t)mo5_mem_read(mo5, 0x2050));
  int pos = (s - 1) << 8;
  for (int i = 0; i < 256; i++) {
    mo5_mem_write(mo5, address++, mo5->disk.buf[pos++]);
  }
}

static void _mo5_mem_write16(mc6809e_t *cpu, uint16_t address, int16_t value) {
  cpu->mputc(address, value >> 8);
  cpu->mputc(address + 1, value);
}

static void _mo5_read_lightpen_pos(mo5_t *mo5) {
  if ((mo5->input.xpen < 0) || (mo5->input.xpen >= 320)) {
    mo5->cpu.cc |= 1;
    return;
  }
  if ((mo5->input.ypen < 0) || (mo5->input.ypen >= 200)) {
    mo5->cpu.cc |= 1;
    return;
  }

  _mo5_mem_write16(&mo5->cpu, mo5->cpu.s + 6, (int16_t)mo5->input.xpen);
  _mo5_mem_write16(&mo5->cpu, mo5->cpu.s + 8, (int16_t)mo5->input.ypen);
  mo5->cpu.cc &= 0xFE;
}

static void _mo5_step_special_opcode(mo5_t *mo5, int io) {
  // thanks to D.Coulom for the next instructions
  // used by his emulator dcmoto
  // TODO:
  switch (io) {
  case 0x14:
  case 0x11F5:
    // read qd-fd sector
    _mo5_read_sector(mo5);
    break;
  case 0x15:
    // write qd-fd sector
    _mo5_diskerror(mo5, 53);
    break;
  case 0x18:
    // qd-fd format
    _mo5_diskerror(mo5, 53);
    break;
  case 0x41:
  case 0x11EC:
    _mo5_read_tape_bit(mo5);
    break;
  case 0x42:
  case 0x11F1: // read tape byte (6809)
  case 0x11ED: // read tape byte (6309 compatibility)
    _mo5_read_tape_byte(mo5);
    break;
  case 0x11F3:
    // init disk controller
    break;
  case 0x45:
    // write tape byte
    _mo5_diskerror(mo5, 53);
    break;
  case 0x4B:
  case 0x11FF:
    // read light pen position
    _mo5_read_lightpen_pos(mo5);
    break;
  case 0x51:
    // print a character
    _mo5_diskerror(mo5, 53);
    break;
  default:
    // TODO: std::cerr << "Invalid opcode " << std::hex << io << '\n';
    break;
  }
}

inline static int _mo5_mem_initLn(mo5_t *mo5) {
  // 11 microsecondes - 41 microsecondes - 12 microsecondes
  if (mo5->display.line_cycle < 23)
    return 0;
  return 0x20;
}

static int _mo5_mem_initN(mo5_t *mo5) {
  // debut à 12 microsecondes ligne 56, fin
  // à 51 microsecondes ligne 255
  if (mo5->display.line_number < 56)
    return 0;
  if (mo5->display.line_number > 255)
    return 0;
  if (mo5->display.line_number == 56 && mo5->display.line_cycle < 24)
    return 0;
  if (mo5->display.line_number == 255 && mo5->display.line_cycle > 62)
    return 0;
  return 0x80;
}

static void _mo5_switch_memo5_bank(mo5_t *mo5, uint16_t address) {
  if (mo5->cartridge.type != 1)
    return;
  if ((address & 0xfffc) != 0xbffc)
    return;
  mo5->cartridge.flags = (mo5->cartridge.flags & 0xfc) | (address & 3);
  _mo5_rombank(mo5);
}

static void _mo5_step_n(mo5_t *mo5, uint32_t clock) {
  const uint32_t excess = mo5->clock_excess;
  mo5->clock_excess = 0;
  if (clock != 1) {
    clock = (clock > excess) ? (clock - excess) : 0;
  }
  uint32_t c = 0;
  while (c < clock) {
    int result = m6809_run_op(&mo5->cpu);
    if (result < 0) {
      _mo5_step_special_opcode(mo5, -result);
      result = 64;
    }
    c += (uint32_t)result;
    mo5->clocks += result;
    if (mo5->clocks >= 45) {
      // 1 frame is 20000 cycles
      // CPU_FREQUENCY / AUDIO_SAMPLE_RATE => 1000000/22050 = 45 cycles at
      // 1MHz
      // => 1 sample at 22050
      const int n_samples = sizeof(mo5->audio.buffer) / sizeof(float);
      mo5->audio.buffer[mo5->audio.sample] = (float)mo5->mem.sound / 255.f;
      mo5->audio.sample = (mo5->audio.sample + 1) % n_samples;
      // when buffer is full, send audio buffer to sound card
      if (mo5->audio.sample == 0) {
        mo5->audio.callback.func(mo5->audio.buffer, n_samples, &mo5);
      }
      mo5->clocks -= 45;
    }

    mo5->display.line_cycle += result;
    // wait for end of line
    if (mo5->display.line_cycle < 64)
      continue;
    mo5->display.line_cycle -= 64;
    mo5->display.line_number++;
    // wait end of frame
    if (mo5->display.line_number < 312)
      continue;
    mo5->display.line_number -= 312;
    m6809_irq(&mo5->cpu);
  }
  mo5->clock_excess = (c > clock) ? (c - clock) : 0;
}

// keyboard matrix initialization
static void _mo5_init_keymap(mo5_t *sys) {
  /*
      http://pulkomandy.tk/wiki/doku.php?id=documentations:hardware:mo5
  */

  //    0     1     2   3   4   5   6   7
  // 0	N	  EFF 	J	H	U	Y	7	6
  // 1	,	  INS 	K	G	I	T	8	5
  // 2	.	  BACK 	L	F	O	R	9	4
  // 3	@	  RIGHT	M	D	P	E	0	3
  // 4		  DOWN 	B	S	/	Z	-	2
  // 5	X	  LEFT 	V	Q	*	A	+	1
  // 6	W	  UP	C	RAZ	ENT	CNT	ACC	STOP
  // 7	SHIFT BASIC

  kbd_init(&sys->kbd, 1);
  const char *keymap =
      // no shift
      "n jhuy76"
      ", kgit85"
      ". lfor94"
      "@ mdpe03"
      "  bs/z-2"
      "x vq*a+1"
      "w c     "
      "        "

      // shift
      "      '&"
      "<     (%"
      ">     )$"
      "^     `#"
      "    ? =\""
      "    : ;!"
      "        "
      "        ";
  // shift key is on column 0, line 7
  kbd_register_modifier(&sys->kbd, 0, 0, 7);
  // ctrl key is on column 5, line 6
  kbd_register_modifier(&sys->kbd, 1, 5, 6);

  for (int shift = 0; shift < 2; shift++) {
    for (int col = 0; col < 8; col++) {
      for (int line = 0; line < 8; line++) {
        int c = keymap[shift * 64 + line * 8 + col];
        if (c != 0x20) {
          kbd_register_key(&sys->kbd, c, col, line, shift ? (1 << 0) : 0);
        }
      }
    }
  }

  // special keys
  kbd_register_key(&sys->kbd, 0x20, 0, 4, 0); // space
  kbd_register_key(&sys->kbd, 0x01, 1, 0, 0); // delete
  kbd_register_key(&sys->kbd, 0x08, 1, 5, 0); // cursor left
  kbd_register_key(&sys->kbd, 0x09, 1, 3, 0); // cursor right
  kbd_register_key(&sys->kbd, 0x0A, 1, 4, 0); // cursor down
  kbd_register_key(&sys->kbd, 0x0B, 1, 6, 0); // cursor up
  kbd_register_key(&sys->kbd, 0x0C, 3, 6, 0); // clr
  kbd_register_key(&sys->kbd, 0x0D, 4, 6, 0); // return
  kbd_register_key(&sys->kbd, 0x0E, 4, 6, 0); // insert
}

void _mo5_audio_callback_snapshot_onsave(chips_audio_callback_t* snapshot) {
    snapshot->func = 0;
    snapshot->user_data = 0;
}

void _mo5_audio_callback_snapshot_onload(chips_audio_callback_t* snapshot, chips_audio_callback_t* sys) {
    snapshot->func = sys->func;
    snapshot->user_data = sys->user_data;
}

void mo5_init(mo5_t *mo5, const mo5_desc_t *desc) {
  mo5->debug = desc->debug;
  m6809_init(&mo5->cpu);
  mo5->cpu.mgetc = desc->mgetc;
  mo5->cpu.mputc = desc->mputc;
  mo5->audio.callback = desc->audio_callback;
  mo5_reset(mo5);
  _mo5_init_keymap(mo5);
}

void mo5_step(mo5_t *mo5, uint32_t micro_seconds) {
  uint32_t num_ticks = clk_us_to_ticks(_MO5_FREQUENCY, micro_seconds);
  if (0 == mo5->debug.callback.func) {
    // run without debug hook
    _mo5_step_n(mo5, num_ticks);
  } else {
    // run with debug hook
    if (!(*mo5->debug.stopped)) {
        _mo5_step_n(mo5, num_ticks);
        mo5->debug.callback.func(mo5->debug.callback.user_data);
    }
  }
  kbd_update(&mo5->kbd, micro_seconds);
  _mo5_screen_draw(mo5);
}

uint8_t _mo5_test_key(mo5_t *mo5, uint8_t key) {
  uint8_t line = (key >> 4) & 0x0F;
  uint8_t col = (key & 0x0F) >> 1;
  uint8_t res = mo5->kbd.scanout_column_masks[line];
  return (res & (1 << col)) ? 0 : 0x80;
}

int8_t mo5_mem_read(mo5_t *mo5, uint16_t address) {
  switch (address >> 12) {
  case 0x0:
  case 0x1:
    return (int8_t)mo5->mem.video[address];
  case 0xa:
    switch (address) {
    case 0xa7c0:
      return mo5->mem.port[0] | _MO5_TAPE_DRIVE_CONNECTED | (mo5->input.penbutton << 5);
    case 0xa7c1:
      return (int8_t)(mo5->mem.port[1] |
                      _mo5_test_key(mo5, mo5->mem.port[1] & 0xfe));
    case 0xa7c2:
      return (int8_t)mo5->mem.port[2];
    case 0xa7c3:
      return (int8_t)(mo5->mem.port[3] | ~_mo5_mem_initN(mo5));
    case 0xa7cb:
      return (mo5->cartridge.flags & 0x3f) |
             ((mo5->cartridge.flags & 0x80) >> 1) |
             ((mo5->cartridge.flags & 0x40) << 1);
    case 0xa7cc:
      return (int8_t)((mo5->mem.port[0x0e] & 4) ? mo5->input.joys_position.value
                                                : mo5->mem.port[0x0c]);
    case 0xa7cd:
      return (int8_t)((mo5->mem.port[0x0f] & 4)
                          ? mo5->input.joy_action | mo5->mem.sound
                          : mo5->mem.port[0x0d]);
    case 0xa7ce:
      return 4;
    case 0xa7d8:
      return ~_mo5_mem_initN(mo5); // disk state byte
    case 0xa7e1:
      return (int8_t)0xff; // printer error number 53 occurs when set to 0
    case 0xa7e6:
      return _mo5_mem_initLn(mo5) << 1;
    case 0xa7e7:
      return _mo5_mem_initN(mo5);
    default:
      if (address < 0xa7c0)
        return (int8_t)(cd90640rom[address & 0x7ff]);
      if (address < 0xa800)
        return (int8_t)(mo5->mem.port[address & 0x3f]);
      return 0;
    }
  case 0xb:
    _mo5_switch_memo5_bank(mo5, address);
    /* fall through */
  case 0xc:
  case 0xd:
  case 0xe: {
    const uint8_t *bank = _mo5_rombank_ptr(mo5, address);
    return bank ? (int8_t)*bank : 0;
  }
  case 0xf:
    EMU_ASSERT(address >= 0xc000);
    return (int8_t)mo5rom[address - 0xc000];
  default:
    EMU_ASSERT(address < 0xa000);
    return (int8_t)mo5->mem.ram[address + 0x2000];
  }
}

void mo5_mem_write(mo5_t *mo5, uint16_t a, uint8_t c) {
  switch (a >> 12) {
  case 0x0:
  case 0x1:
    mo5->mem.video[a] = c;
    break;
  case 0xa:
    switch (a) {
    case 0xa7c0:
      mo5->mem.port[0] = c & 0x5f;
      _mo5_videoram(mo5);
      break;
    case 0xa7c1:
      mo5->mem.port[1] = c & 0x7f;
      mo5->mem.sound = (c & 1) << 5;
      break;
    case 0xa7c2:
      mo5->mem.port[2] = c & 0x3f;
      break;
    case 0xa7c3:
      mo5->mem.port[3] = c & 0x3f;
      break;
    case 0xa7cb:
      mo5->cartridge.flags = c;
      _mo5_rombank(mo5);
      break;
    case 0xa7cc:
      mo5->mem.port[0x0c] = c;
      return;
    case 0xa7cd:
      mo5->mem.port[0x0d] = c;
      mo5->mem.sound = c & 0x3f;
      return;
    case 0xa7ce:
      mo5->mem.port[0x0e] = c;
      return; // registre controle position joysticks
    case 0xa7cf:
      mo5->mem.port[0x0f] = c;
      return; // registre controle action - musique
    }
    break;
  case 0xb:
  case 0xc:
  case 0xd:
  case 0xe:
    if (((mo5->cartridge.flags & 0x0c) == 0x0c) &&
        (mo5->cartridge.type == 0)) {
      uint8_t *bank = _mo5_rombank_ptr(mo5, a);
      if (bank) {
        *bank = c;
      }
    }
    break;
  case 0xf:
    break;
  default:
    EMU_ASSERT(a < 0xa000);
    mo5->mem.ram[a + 0x2000] = c;
  }
}

gfx_display_info_t mo5_display_info(mo5_t *mo5) {
    EMU_ASSERT(mo5);
    const gfx_display_info_t res = {
        .frame = {
            .dim = {
                .width = SCREEN_WIDTH,
                .height = SCREEN_HEIGHT,
            },
            .buffer = {
                .ptr = mo5->display.screen,
                .size = SCREEN_WIDTH*SCREEN_HEIGHT,
            },
            .bytes_per_pixel = 1
        },
        .screen = {
            .x = 0,
            .y = 0,
            .width = SCREEN_WIDTH,
            .height = SCREEN_HEIGHT,
        },
        .palette = {
            .ptr = _mo5_palette,
            .size = 256 * sizeof(uint32_t),
        }
    };
    return res;
}

void mo5_key_down(mo5_t *sys, int key_code) {
  kbd_key_down(&sys->kbd, key_code);
}

void mo5_key_up(mo5_t *sys, int key_code) { kbd_key_up(&sys->kbd, key_code); }

bool mo5_insert_tape(mo5_t *sys, gfx_range_t data) {
  if ((data.size > 0) && !data.ptr) {
    return false;
  }
  const size_t size =
      (data.size < MO5_MAX_TAPE_SIZE) ? data.size : MO5_MAX_TAPE_SIZE;
  sys->tape.bit = 0;
  sys->tape.pos = -1;
  sys->tape.size = size;
  memset(sys->tape.buf, 0, sizeof(sys->tape.buf));
  if (size > 0) {
    memcpy(sys->tape.buf, data.ptr, size);
  }
  return true;
}

bool mo5_insert_disk(mo5_t *sys, gfx_range_t data) {
  if ((data.size > 0) && !data.ptr) {
    return false;
  }
  sys->disk.size =
      (data.size < MO5_MAX_TAPE_SIZE) ? data.size : MO5_MAX_TAPE_SIZE;
  memset(sys->disk.buf, 0, sizeof(sys->disk.buf));
  if (sys->disk.size > 0) {
    memcpy(sys->disk.buf, data.ptr, sys->disk.size);
  }
  mo5_reset(sys);
  return true;
}

bool mo5_insert_cartridge(mo5_t *sys, gfx_range_t data) {
  if ((data.size > 0) && !data.ptr) {
    return false;
  }
  sys->cartridge.size =
      (data.size < MO5_MAX_CARTRIDGE_SIZE) ? data.size : MO5_MAX_CARTRIDGE_SIZE;
  memset(sys->mem.cartridge, 0, sizeof(sys->mem.cartridge));
  if (sys->cartridge.size > 0) {
    memcpy(sys->mem.cartridge, data.ptr, sys->cartridge.size);
  }
  for (int i = 0; i < 0xc000; i++)
    sys->mem.ram[i] = -((i & 0x80) >> 7);
  sys->cartridge.type = 0; // cartouche <= 16 Ko
  if (sys->cartridge.size > 0x4000)
    sys->cartridge.type = 1; // bank switch system
  sys->cartridge.flags = 4;  // cartridge enabled, write disabled, bank 0;
  mo5_prog_init(sys);
  return true;
}

bool mo5_load_snapshot(mo5_t* sys, uint32_t version, mo5_t* src) {
    EMU_ASSERT(sys && src);
    if (version != EMU_SNAPSHOT_VERSION) {
        return false;
    }
    static mo5_t im;
    im = *src;
    if (im.tape.size > sizeof(im.tape.buf)) {
        im.tape.size = sizeof(im.tape.buf);
    }
    if (im.disk.size > sizeof(im.disk.buf)) {
        im.disk.size = sizeof(im.disk.buf);
    }
    if (im.cartridge.size > sizeof(im.mem.cartridge)) {
        im.cartridge.size = sizeof(im.mem.cartridge);
    }
    _mo5_audio_callback_snapshot_onload(&im.audio.callback, &sys->audio.callback);
    *sys = im;
    _mo5_videoram(sys);
    _mo5_rombank(sys);
    return true;
}

uint32_t mo5_save_snapshot(mo5_t* sys, mo5_t* dst) {
    EMU_ASSERT(sys && dst);
    *dst = *sys;
    _mo5_audio_callback_snapshot_onsave(&dst->audio.callback);
    return EMU_SNAPSHOT_VERSION;
}
