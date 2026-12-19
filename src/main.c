#include <debug.h>
#include <fileioc.h>
#include <graphx.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/lcd.h>
#include <sys/rtc.h>
#include <ti/getcsc.h>
#include <ti/screen.h>
#include <time.h>

#define ANIMATION_CLOCKS_REVEAL (CLOCKS_PER_SEC / 3)
#define ANIMATION_CLOCKS_TILE (CLOCKS_PER_SEC / 4)

#ifndef NDEBUG

#define __startprof(id)                                                        \
  do {                                                                         \
    __proftimers[(id)] = clock();                                              \
  } while (0)

#define __stopprof(id)                                                         \
  do {                                                                         \
    dbg_printf("[%s] clocks: %lu\n", __profstrings[(id)],                      \
               clock() - __proftimers[(id)]);                                  \
  } while (0)

#define PROF_DRAW 0
#define PROF_STEP 1
#define PROF_GUESSES 2
#define PROF_ANSWERS 3
#define PROF_ANIMATION 4
#define PROF_COLORS 5
#define PROF_CALC_RESULT 6
#define PROF_GUESS 7
#define PROF_RESULT 8
#define PROF_MAX 9

static clock_t __proftimers[PROF_MAX];

static const char *__profstrings[PROF_MAX] = {
    "draw()",        "step()",         "draw.guesses",
    "draw.answers",  "draw.animation", "draw.colors",
    "calc_result()", "draw.guess",     "draw.result"};

#else

#define __startprof(tag) /* no-op */
#define __stopprof(tag)  /* no-op */

#endif

#define CURSOR_NONE 4

const uint8_t tile_colors[] = {255, 224, 70, 228, 28, 229, 113, 63, 74};
const uint8_t tile_text_colors[] = {255, 255, 0, 0, 255, 0, 255};
const uint8_t result_colors[] = {255, 181, 0, 224};
unsigned digit_lengths[10]; // 0-9

typedef enum { screen_game, screen_data } screen_t;

typedef enum {
  animation_type_none = 0,
  animation_type_tile,  // a tile moves to the current guess section
  animation_type_reveal // a guess's accuracy is being revealed
} animation_type_t;

typedef union {
  struct {
    unsigned index;
  } tile;
} animation_data_t;

/** get the color at the given 0-based index in this pack */
#define get_color_at(p, i) (((p) >> ((i) * 3)) & 0b111)
/** set the color at the given 0-based index in this pack */
#define set_color_at(p, i, v)                                                  \
  ((p) = ((p) & ~(0b111 << ((i) * 3))) | (((v) & 0b111) << ((i) * 3)))

#define start_animation(type)                                                  \
  do {                                                                         \
    game.animation_type = (type);                                              \
    game.animation_start = clock();                                            \
  } while (0)
#define stop_animation()                                                       \
  do {                                                                         \
    game.animation_type = animation_type_none;                                 \
  } while (0)

typedef struct {
  screen_t screen;

  unsigned ans;         // packed answer
  unsigned guesses[8];  // packed guesses
  unsigned num_guesses; // number of guesses already made
  unsigned cursor;      // currently selected slot, 0-4, 0 for none selected

  animation_type_t animation_type;
  clock_t animation_start;
  animation_data_t animation;
} game_t;

static game_t game;

#define SAVE_DATA_FILENAME "MSTMDSAV"
#define SAVE_DATA_MAGIC 0x8a4d02
#define GAME_SAVE_FILENAME "MSTMDGAM"
#define GAME_SAVE_MAGIC 0x28a401

typedef struct {
  unsigned magic;
  unsigned plays[8];      // plays solved in N-1 rounds
  unsigned started_plays; // total number of plays started
  unsigned failed_plays;  // plays not solved in 8 rounds
} save_data_t;

static save_data_t save_data = {.magic = SAVE_DATA_MAGIC, .plays = {0}};

typedef struct {
  unsigned magic;
  game_t game;
} game_save_t;

static void load_save_data(void) {
  uint8_t var = ti_Open(SAVE_DATA_FILENAME, "r");
  if (!var) {
    return;
  }

  save_data_t read_buf;

  if (ti_GetSize(var) != sizeof(save_data_t)) {
    goto end;
  }

  ti_Read(&read_buf, sizeof(save_data_t), 1, var);
  if (read_buf.magic != SAVE_DATA_MAGIC) {
    goto end;
  }

  memcpy(&save_data, &read_buf, sizeof(save_data_t));

end:
  ti_Close(var);
  return;
}

/** store save data, return true on success */
static bool store_save_data(void) {
  bool result = false;

  uint8_t var = ti_Open(SAVE_DATA_FILENAME, "w");
  if (!var) {
    return false;
  }

  size_t written = ti_Write(&save_data, sizeof(save_data_t), 1, var);
  if (!written) {
    goto end;
  }

  ti_SetArchiveStatus(true, var);

  result = true;

end:
  ti_Close(var);
  return result;
}

static bool load_game_data(void) {
  static game_save_t save;

  uint8_t var = ti_Open(GAME_SAVE_FILENAME, "r");
  if (!var) {
    return false;
  }
  if (ti_GetSize(var) != sizeof(save)) {
    goto end;
  }

  size_t read = ti_Read(&save, sizeof(save), 1, var);
  if (!read || save.magic != GAME_SAVE_MAGIC) {
    goto end;
  }

  memcpy(&game, &save.game, sizeof(game));

  ti_Close(var);
  return true;

end:
  ti_Close(var);
  return false;
}

static bool store_game_data(void) {
  static game_save_t save;

  uint8_t var = ti_Open(GAME_SAVE_FILENAME, "w");
  if (!var) {
    return false;
  }

  save.magic = GAME_SAVE_MAGIC;
  memcpy(&save.game, &game, sizeof(game));

  size_t written = ti_Write(&save, sizeof(save), 1, var);
  if (!written) {
    ti_Close(var);
    ti_Delete(GAME_SAVE_FILENAME);
    return false;
  }

  ti_Close(var);
  return true;
}

#define is_game_over                                                           \
  (game.num_guesses >= 8 ||                                                    \
   (game.num_guesses != 0 && game.ans == game.guesses[game.num_guesses - 1]))

static unsigned calc_result(unsigned guess) {
  __startprof(PROF_CALC_RESULT);
  uint8_t pos[7];
  memset(pos, CURSOR_NONE, sizeof(pos));
  for (unsigned i = 0; i < 4; i++) {
    pos[get_color_at(game.ans, i)] = i;
  }
  unsigned black = 0, white = 0;
  for (unsigned i = 0; i < 4; i++) {
    unsigned guessed = get_color_at(guess, i);
    if (pos[guessed] == i) {
      black++;
    } else if (pos[guessed] != CURSOR_NONE) {
      white++;
    }
  }
  unsigned result = 0;
  while (white--) {
    result = (result << 2) | 0b01;
  }
  while (black--) {
    result = (result << 2) | 0b10;
  }
  __stopprof(PROF_CALC_RESULT);
  return result;
}

// checks if the current guess is resolved
static void check_guess(void) {
  if (is_game_over) {
    return;
  }
  for (unsigned i = 0; i < 4; i++) {
    if (!get_color_at(game.guesses[game.num_guesses], i)) {
      return;
    }
  }
  game.num_guesses++;
  store_game_data();
  start_animation(animation_type_reveal);
  if (is_game_over) {
    if (game.ans == game.guesses[game.num_guesses - 1]) {
      save_data.plays[game.num_guesses - 1]++;
    } else {
      save_data.failed_plays++;
    }
    store_save_data();
  }
}

static void handle_del(void) {
  if (is_game_over) {
    return;
  }
  if (!game.guesses[game.num_guesses]) {
    return;
  }
  unsigned pos =
      (sizeof(int) * 8 - __builtin_clz(game.guesses[game.num_guesses]) - 1) / 3;
  set_color_at(game.guesses[game.num_guesses], pos, 0);
}

static void handle_tilesel(unsigned num) {
  if (is_game_over) {
    return;
  }
  if (game.cursor == num) {
    game.cursor = CURSOR_NONE;
  } else if (get_color_at(game.guesses[game.num_guesses], num)) {
    set_color_at(game.guesses[game.num_guesses], num, 0);
  } else {
    game.cursor = num;
  }
}

static void handle_colorsel(unsigned num) {
  if (is_game_over) {
    return;
  }
  for (unsigned tile = 0; tile < 4; tile++) {
    unsigned color = get_color_at(game.guesses[game.num_guesses], tile);
    if (color == num) {
      return;
    }
  }
  if (game.cursor != CURSOR_NONE) {
    set_color_at(game.guesses[game.num_guesses], game.cursor, num);
    game.animation.tile.index = game.cursor;
    game.cursor = CURSOR_NONE;
    goto finish_sel;
  } else {
    for (unsigned tile = 0; tile < 4; tile++) {
      unsigned color = get_color_at(game.guesses[game.num_guesses], tile);
      if (!color) {
        set_color_at(game.guesses[game.num_guesses], tile, num);
        game.animation.tile.index = tile;
        goto finish_sel;
      }
    }
    return;
  }

finish_sel:
  store_game_data();
  start_animation(animation_type_tile);
}

/** start a new game */
static void reset(void) {
  game.screen = screen_game;
  memset(game.guesses, 0, sizeof(game.guesses));
  game.num_guesses = 0;
  game.cursor = CURSOR_NONE;
  game.animation_type = animation_type_none;

  unsigned used = 0; // bits 1-6 for choices 1-6
  for (unsigned i = 0; i < 4; i++) {
    unsigned cur;
    do {
      cur = (unsigned)rand() % 6 + 1;
    } while (used & (1 << cur));
    set_color_at(game.ans, i, cur);
    used |= 1 << cur;
  }

  save_data.started_plays++;
  store_save_data();
}

#define MARGIN_X 4
#define MARGIN_Y 4
#define COLUMN_SEP 8
#define RESULT_SEP 5
#define TILE_SEP_X 4
#define TILE_SEP_Y 4
#define COLORS_SEP_X 3
#define LABEL_SEP_Y 8
#define GRAPH_LABEL_SEP_Y 4

// string widths
#define STATS_TITLE_WIDTH 144
#define STATS_BACK_WIDTH 83

// sizes
#define FONT_SIZE 8
#define TILE_SIZE 25
#define RESULT_SIZE 9

// top-left positions
#define GUESSES_X (MARGIN_X)
#define GUESSES_Y (MARGIN_Y)
#define COLORS_X                                                               \
  (MARGIN_X + (TILE_SIZE + TILE_SEP_X) * 4 + TILE_SIZE + COLUMN_SEP)
#define COLORS_Y (MARGIN_Y + 7 * (TILE_SEP_Y + TILE_SIZE))
#define ANSWER_X                                                               \
  (MARGIN_X + (TILE_SIZE + TILE_SEP_X) * 4 + TILE_SIZE + COLUMN_SEP +          \
   TILE_SIZE + COLORS_SEP_X)
#define ANSWER_Y (MARGIN_Y + 5 * (TILE_SEP_Y + TILE_SIZE))

#define TITLE_RX (LCD_WIDTH - MARGIN_X)
#define TITLE_Y (MARGIN_Y)
#define HELP_RX (TITLE_RX)
#define HELP_Y(line)                                                           \
  (TITLE_Y + 2 * FONT_SIZE + LABEL_SEP_Y + (FONT_SIZE + LABEL_SEP_Y) * (line))

#define GUESS_CX(tile)                                                         \
  (GUESSES_X + TILE_SIZE / 2 + (TILE_SIZE + TILE_SEP_X) * (tile))
#define GUESS_CY(guess)                                                        \
  (GUESSES_Y + TILE_SIZE / 2 + (TILE_SIZE + TILE_SEP_Y) * (7 - (guess)))
#define RESULT_CX(result)                                                      \
  (GUESS_CX(4) - (RESULT_SEP + RESULT_SIZE) / 2 +                              \
   ((result) & 1 ? RESULT_SEP + RESULT_SIZE : 0))
#define RESULT_CY(guess, result)                                               \
  (GUESS_CY(guess) - (RESULT_SEP + RESULT_SIZE) / 2 +                          \
   ((result) & 2 ? RESULT_SEP + RESULT_SIZE : 0))
// color from 1-6
#define COLOR_CX(color)                                                        \
  (COLORS_X + TILE_SIZE / 2 + (TILE_SIZE + COLORS_SEP_X) * ((color) - 1))
#define COLOR_CY (COLORS_Y + TILE_SIZE / 2)
#define ANSWER_CX(tile)                                                        \
  (ANSWER_X + TILE_SIZE / 2 + (COLORS_SEP_X + TILE_SIZE) * (tile))
#define ANSWER_CY (ANSWER_Y + TILE_SIZE / 2)
#define ANSWER_TEXT_CX (ANSWER_CX(2) - (TILE_SIZE + COLORS_SEP_X) / 2)
#define ANSWER_TEXT_CY (ANSWER_CY - TILE_SIZE / 2 - LABEL_SEP_Y - FONT_SIZE / 2)

static void draw_tile(unsigned x, unsigned y, unsigned color_idx) {
  gfx_SetTextFGColor(tile_text_colors[color_idx]);
  gfx_SetTextBGColor(tile_colors[color_idx]);
  gfx_SetTextTransparentColor(tile_colors[color_idx]);
  gfx_SetColor(tile_colors[color_idx]);

  gfx_FillCircle_NoClip(x, y, TILE_SIZE / 2);
  gfx_SetColor(0);
  gfx_Circle_NoClip(x, y, TILE_SIZE / 2);

  gfx_SetTextXY(x - digit_lengths[color_idx] / 2 + 1, y - FONT_SIZE / 2 + 1);
  gfx_PrintUInt(color_idx, 1);
}

/** prints text centered in both x and y at the given location */
static void draw_center_text(const char *str, unsigned x, unsigned y,
                             unsigned fg, unsigned bg) {
  gfx_SetTextFGColor(fg);
  gfx_SetTextBGColor(bg);
  gfx_SetTextTransparentColor(bg);
  gfx_PrintStringXY(str, x - gfx_GetStringWidth(str) / 2, y - FONT_SIZE / 2);
}

/** prints text right-aligned at the given top-right corner */
static void draw_right_aligned_text(const char *str, unsigned x, unsigned y) {
  gfx_PrintStringXY(str, x - gfx_GetStringWidth(str), y);
}

static void draw_game(void) {
  gfx_FillScreen(255);

  // help text
  gfx_SetTextFGColor(0);
  gfx_SetTextBGColor(255);
  gfx_SetTextTransparentColor(255);
  gfx_SetTextScale(2, 2);
  draw_right_aligned_text("MSTRMIND", TITLE_RX, TITLE_Y);
  gfx_SetTextScale(1, 1);
  draw_right_aligned_text("made by @jollyroger182", HELP_RX, HELP_Y(0));
  draw_right_aligned_text("[y=] - [trace] : slots", HELP_RX, HELP_Y(1));
  draw_right_aligned_text("[mode] : restart", HELP_RX, HELP_Y(2));
  draw_right_aligned_text("[vars] : stats", HELP_RX, HELP_Y(3));

  __startprof(PROF_GUESSES);
  for (unsigned guess = 0; guess < 8; guess++) {
    // guesses
    __startprof(PROF_GUESS);
    for (unsigned tile = 0; tile < 4; tile++) {
      draw_tile(GUESS_CX(tile), GUESS_CY(guess),
                (guess != game.num_guesses ||
                 game.animation_type != animation_type_tile ||
                 game.animation.tile.index != tile)
                    ? get_color_at(game.guesses[guess], tile)
                    : 0);
      if (game.num_guesses == guess && game.cursor == tile) {
        gfx_Circle_NoClip(GUESS_CX(tile), GUESS_CY(guess), TILE_SIZE / 2 + 1);
      }
    }
    __stopprof(PROF_GUESS);

    // results
    __startprof(PROF_RESULT);
    unsigned result =
        game.num_guesses > guess ? calc_result(game.guesses[guess]) : 0;
    int revealed_tiles =
        guess == game.num_guesses - 1 &&
                game.animation_type == animation_type_reveal
            ? (clock() - game.animation_start) / ANIMATION_CLOCKS_REVEAL
            : -1;
    for (unsigned tile = 0; tile < 4; tile++) {
      if (guess != game.num_guesses - 1 ||
          game.animation_type != animation_type_reveal ||
          (revealed_tiles >= (int)tile)) {
        gfx_SetColor(result_colors[(result >> (tile * 2)) & 0b11]);
        gfx_FillCircle_NoClip(RESULT_CX(tile), RESULT_CY(guess, tile),
                              RESULT_SIZE / 2);
      }
      gfx_SetColor(0);
      gfx_Circle_NoClip(RESULT_CX(tile), RESULT_CY(guess, tile),
                        RESULT_SIZE / 2);
    }
    __stopprof(PROF_RESULT);
  }
  __stopprof(PROF_GUESSES);

  // answer
  __startprof(PROF_ANSWERS);
  if (is_game_over && !game.animation_type) {
    for (unsigned tile = 0; tile < 4; tile++) {
      draw_tile(ANSWER_CX(tile), ANSWER_CY, get_color_at(game.ans, tile));
    }

    draw_center_text("Answer", ANSWER_TEXT_CX, ANSWER_TEXT_CY, 0, 255);
  }
  __stopprof(PROF_ANSWERS);

  // color choices
  __startprof(PROF_COLORS);
  unsigned used = 0;
  if (game.num_guesses < 8 || game.animation_type == animation_type_reveal) {
    for (unsigned tile = 0; tile < 4; tile++) {
      used |= 1 << get_color_at(
                  game.guesses[game.animation_type == animation_type_reveal
                                   ? game.num_guesses - 1
                                   : game.num_guesses],
                  tile);
    }
  }
  for (unsigned color = 1; color <= 6; color++) {
    if (!(used & (1 << color))) {
      draw_tile(COLOR_CX(color), COLOR_CY, color);
    }
  }
  __stopprof(PROF_COLORS);

  // animations
  __startprof(PROF_ANIMATION);
  switch (game.animation_type) {
  case animation_type_none:
    break;
  case animation_type_tile: {
    clock_t elapsed = clock() - game.animation_start;
    unsigned color =
        get_color_at(game.guesses[game.num_guesses], game.animation.tile.index);

    int startX = COLOR_CX(color);
    int endX = GUESS_CX(game.animation.tile.index);
    int x =
        startX + (endX - startX) * (long)elapsed / (long)ANIMATION_CLOCKS_TILE;

    int startY = COLOR_CY;
    int endY = GUESS_CY(game.num_guesses);
    int y =
        startY + (endY - startY) * (long)elapsed / (long)ANIMATION_CLOCKS_TILE;

    draw_tile(x < endX ? endX : x, y < endY ? endY : y, color);
    if (elapsed > ANIMATION_CLOCKS_TILE) {
      stop_animation();
      check_guess();
    }
    break;
  }
  case animation_type_reveal: {
    // already displayed in the code above
    if ((clock() - game.animation_start) / ANIMATION_CLOCKS_REVEAL >=
        (unsigned)__builtin_popcount(
            calc_result(game.guesses[game.num_guesses - 1]))) {
      stop_animation();
    }
    break;
  }
  }
  __stopprof(PROF_ANIMATION);
}

static void draw_data(void) {
  gfx_FillScreen(255);

  gfx_SetColor(0);
  gfx_SetTextFGColor(0);
  gfx_SetTextBGColor(255);
  gfx_SetTextTransparentColor(255);

  gfx_SetTextScale(2, 2);
  draw_right_aligned_text("MSTRSTATS", LCD_WIDTH - MARGIN_X, MARGIN_Y);
  gfx_SetTextScale(1, 1);
  draw_right_aligned_text("[vars] : back", LCD_WIDTH - MARGIN_X,
                          MARGIN_Y + FONT_SIZE * 2 + LABEL_SEP_Y * 1);

  gfx_PrintStringXY("Games started: ", MARGIN_X, MARGIN_Y);
  gfx_PrintUInt(save_data.started_plays, 1);

  gfx_PrintStringXY("Games failed: ", MARGIN_X,
                    MARGIN_Y + FONT_SIZE + LABEL_SEP_Y);
  gfx_PrintUInt(save_data.failed_plays, 1);

  unsigned startY = MARGIN_Y + FONT_SIZE * 2 + LABEL_SEP_Y * 3;
  unsigned endY = LCD_HEIGHT - MARGIN_Y - FONT_SIZE - LABEL_SEP_Y;

  gfx_PrintStringXY("Plays  ", MARGIN_X,
                    MARGIN_Y + FONT_SIZE * 2 + LABEL_SEP_Y * 3);
  unsigned startX = gfx_GetTextX();

  gfx_PrintStringXY("Solved in", MARGIN_X, endY + LABEL_SEP_Y);
  unsigned startX2 = gfx_GetTextX();
  startX = startX2 > startX ? startX2 : startX;

  unsigned endX = LCD_WIDTH - MARGIN_X;

  unsigned segmentWidth = (endX - startX) / 8;
  unsigned barWidth = segmentWidth * 4 / 5;
  unsigned maxBarHeight = endY - startY - GRAPH_LABEL_SEP_Y - FONT_SIZE;

  gfx_VertLine_NoClip(startX, startY, endY - startY);
  gfx_HorizLine_NoClip(startX, endY, endX - startX);

  unsigned maxPlays = 0;
  for (unsigned i = 0; i < 8; i++) {
    maxPlays = save_data.plays[i] > maxPlays ? save_data.plays[i] : maxPlays;
    gfx_SetTextXY(startX + segmentWidth / 2 + segmentWidth * i -
                      digit_lengths[i + 1] / 2 + 1,
                  endY + LABEL_SEP_Y);
    gfx_PrintUInt(i + 1, 1);
  }

  for (unsigned i = 0; i < 8; i++) {
    unsigned height =
        maxPlays ? maxBarHeight * save_data.plays[i] / maxPlays : 0;
    gfx_SetColor(tile_colors[i + 1]);
    gfx_FillRectangle_NoClip(startX + (segmentWidth - barWidth) / 2 +
                                 segmentWidth * i,
                             endY - height, barWidth, height);
    gfx_SetTextXY(startX + segmentWidth / 2 + segmentWidth * i -
                      digit_lengths[i + 1] / 2 + 1,
                  endY - height - GRAPH_LABEL_SEP_Y - FONT_SIZE);
    gfx_PrintUInt(save_data.plays[i], 1);
  }
}

static void draw(void) {
  switch (game.screen) {
  case screen_game:
    draw_game();
    break;
  case screen_data:
    draw_data();
    break;
  }
}

static bool step(void) {
  __startprof(PROF_STEP);

  uint8_t key = os_GetCSC();

  switch (game.screen) {
  case screen_game:
    if (!game.animation_type) {
      switch (key) {
      case 0:
        break;

      case sk_Clear:
        return false;

      case sk_Vars:
        game.screen = screen_data;
        break;

      case sk_Mode:
        reset();
        break;

      case sk_Del:
        handle_del();
        break;

      case sk_Yequ:
        handle_tilesel(0);
        break;
      case sk_Window:
        handle_tilesel(1);
        break;
      case sk_Zoom:
        handle_tilesel(2);
        break;
      case sk_Trace:
        handle_tilesel(3);
        break;

#define HANDLE(i)                                                              \
  case sk_##i:                                                                 \
    handle_colorsel(i);                                                        \
    break

        HANDLE(1);
        HANDLE(2);
        HANDLE(3);
        HANDLE(4);
        HANDLE(5);
        HANDLE(6);

#undef HANDLE
      }
    }
    break;

  case screen_data:
    switch (key) {
    case sk_Clear:
      return false;

    case sk_Vars:
      game.screen = screen_game;
      break;
    }
    break;
  }

  __stopprof(PROF_STEP);

  return true;
}

static void before_gc(void) { gfx_End(); }
static void after_gc(void) {
  gfx_Begin();
  gfx_SetDrawBuffer();
}

int main(void) {
  srand((unsigned)rtc_Time());
  load_save_data();

  gfx_Begin();
  gfx_SetDrawBuffer();
  ti_SetGCBehavior(before_gc, after_gc);

  for (unsigned i = 0; i < 10; i++) {
    gfx_SetTextXY(0, 0);
    gfx_PrintChar('0' + i);
    digit_lengths[i] = gfx_GetTextX();
  }

  if (!load_game_data())
    reset();

  while (step()) {
    __startprof(PROF_DRAW);
    draw();
    __stopprof(PROF_DRAW);
    gfx_SwapDraw();
  }

  gfx_End();
  ti_SetGCBehavior(NULL, NULL);

  return 0;
}
