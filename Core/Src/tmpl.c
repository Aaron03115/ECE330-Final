/**
 * Battleship implementation for the STM32F407 (ECE 330L final project)
 *
 * @file tmpl.c
 *
 * Template by Jacob Smith, completed game logic / display / sound added.
 *
 * HOW IT FITS TOGETHER
 *   - timer_step() runs every 1 ms from SysTick_Handler. It polls the inputs,
 *     builds the picture for the 8 seven segment displays, applies PWM dimming
 *     and cursor blinking, and writes the displays.
 *   - game_logic() runs in the main loop and is a small state machine
 *     (start -> P1 place -> P2 place -> alternating turns -> result).
 *   - Sound effects reuse the lab 6 song engine in the TIM7 interrupt
 *     (Song[], Music_ON, INDEX, COUNT ...).
 *
 * CONTROLS
 *   Pot PA1 (ADC1 ch1) : cursor column        Pot PA2 (ADC1 ch2) : cursor row
 *   Slide switch SW0   : OFF = horizontal segment map, ON = vertical segment map
 *   Button PC10        : place boat / fire / continue
 *   Button PC11        : (while placing) clear my boats and start over
 */

// headers
#include "tmpl.h"
#include <string.h>

// character table from seg7.c (common anode, so the patterns are inverted)
extern unsigned char _7SEG_ASCII[];

/* ========================================================================== */
/* Hardware configuration -- CHECK THESE AGAINST YOUR BOARD                    */
/* ========================================================================== */
#define SWITCH_IDR          (GPIOB->IDR)  // ASSUMED: the 16 slide switches are on PB0..PB15
#define SW_MAP_SELECT       (1u << 0)     // SW0 selects horizontal (0) / vertical (1) map
#define BUTTON_IDR          (GPIOC->IDR)  // push buttons PC10 and PC11
#define BUTTON_FIRE_BIT     10            // PC10: place / fire / continue
#define BUTTON_CLEAR_BIT    11            // PC11: clear my boats
#define BUTTON_ACTIVE_LEVEL 1             // ASSUMED: a pressed button reads 1 (set to 0 if it reads 0)
#define POT_X_INVERT        0             // 1 = reverse the left/right direction of the column pot
#define POT_Y_INVERT        0             // 1 = reverse the up/down direction of the row pot

/* ========================================================================== */
/* Tuning constants                                                            */
/* ========================================================================== */
#define POT_HYSTERESIS   80    // ADC counts a pot must move past a cell edge before the cursor moves
#define DEBOUNCE_MS      20    // button must be stable this long
#define PWM_PERIOD_MS    10    // 10 ms frame = 100 Hz, 10 brightness steps
#define BLINK_MS         200   // cursor blink half period
#define MARQUEE_STEP_MS  250   // time per marquee scroll step
#define BOATS_SINGLE     3     // single segment boats per player
#define BOATS_DOUBLE     2     // double segment boats per player
#define BOATS_TOTAL      (BOATS_SINGLE + 2 * BOATS_DOUBLE) // 7 segments to sink

/* ========================================================================== */
/* Types and data                                                              */
/* ========================================================================== */

/// one segment on a map: which map, which row, which column
typedef struct
{
	bool vertical;
	int  row;
	int  col;
} cell_ref;

/// what the 8 displays are currently doing
typedef enum { DISP_BLANK, DISP_TEXT, DISP_MARQUEE, DISP_MAP } disp_mode_e;

/// what a map picture shows
typedef enum { VIEW_SHIPS, VIEW_SHOTS } view_kind_e;

// forward declarations
static void poll_switches ( void );
static void poll_buttons ( void );
static void poll_potentiometers ( void );
static void update_cursor ( void );
static unsigned short adc_read ( int channel );

static fn_state state_start;
static fn_state state_p1_place;
static fn_state state_p2_place;
static fn_state state_p1_turn;
static fn_state state_p2_turn;
static fn_state state_result;

// data
// one function per state, game_logic() just runs whichever one we're in
static fn_state *_pfn_states[] =
{
	[STATE_START]    = state_start,
	[STATE_P1_PLACE] = state_p1_place,
	[STATE_P2_PLACE] = state_p2_place,
	[STATE_P1_TURN]  = state_p1_turn,
	[STATE_P2_TURN]  = state_p2_turn,
	[STATE_RESULT]   = state_result,
};

/// raw device state, written by timer_step() (interrupt), read by the game
static volatile struct
{
	unsigned short sw;         // the slide switches (16 switches -> 16 bits)
	bool pc10;                 // true IF PC10 is down ELSE false (debounced)
	bool pc11;                 // true IF PC11 is down ELSE false (debounced)
	bool pc10_event;           // set on each PC10 press, cleared by the game
	bool pc11_event;           // set on each PC11 press, cleared by the game
	unsigned short _pa[3];     // filtered potentiometer values: PA1, PA2, PA3 (0..4095)
	unsigned int time;         // ms since the board started (incremented by SysTick)
}
device_state;

/// the cursor, derived from the switches and potentiometers
static volatile struct
{
	bool vertical;             // which map the cursor is on
	int  row;
	int  col;
}
cursor = { false, -1, -1 };

/// what the display should show (written by the game, read by timer_step)
static volatile struct
{
	disp_mode_e mode;
	char        text[48];      // text for DISP_TEXT / DISP_MARQUEE
	unsigned    len;
	unsigned    t0;            // time the text was set (marquee scroll origin)
	view_kind_e view;          // for DISP_MAP
	int         player;        // for DISP_MAP: whose map
	int         cursor_len;    // for DISP_MAP: 0 = no cursor, 1 or 2 = segments blinking
}
disp;

// player data
//   players[X].maps[SHIP] : X's boats               (1 = boat)
//   players[X].maps[SHOT] : shots fired AT player X (1 = shot)
static player players[PLAYER_QUANTITY];

// game flow
static int      state;         // current game_state_e
static int      phase;         // step inside the current state
static unsigned phase_t0;      // time the current phase began
static int      place_step;    // boats placed so far by the current placer (0..5)
static int      winner;        // player_e of the winner
static bool     last_was_hit;  // result of the last shot
static bool     initialized;   // timer_step does nothing until battleship_init() ran

/* ========================================================================== */
/* Sound effects (lab 6 song engine: {note, size, tempo, space, end})          */
/* duration of a note = tempo / size ms, last 'space' ms of it is silent       */
/* ========================================================================== */
// little jingle on the title screen
static const Music snd_start[] =
{
	{ C5, _8th, 1000, 10, 0 }, { E5, _8th, 1000, 10, 0 },
	{ G5, _8th, 1000, 10, 0 }, { C6, quarter, 1000, 10, 1 },
};

// quick blip when a boat goes down
static const Music snd_place[] =
{
	{ E6, _16th, 1000, 5, 1 },
};

// low buzz = nope, cant do that
static const Music snd_invalid[] =
{
	{ 1200, _16th, 1000, 5, 0 }, { 1500, _16th, 1000, 5, 1 },
};

// explosion: fast falling sweep ending in a low boom
static const Music snd_explosion[] =
{
	{  284, 25, 1000, 0, 0 }, {  340, 25, 1000, 0, 0 }, {  400, 25, 1000, 0, 0 },
	{  480, 25, 1000, 0, 0 }, {  580, 25, 1000, 0, 0 }, {  700, 25, 1000, 0, 0 },
	{  850, 25, 1000, 0, 0 }, { 1000, 25, 1000, 0, 0 }, { 1200, 25, 1000, 0, 0 },
	{ 1500, 25, 1000, 0, 0 }, { 2400,  6, 1000, 20, 1 },
};

// splash: short, high, falling blips
static const Music snd_splash[] =
{
	{ B6, 32, 1000, 3, 0 }, { 40, 32, 1000, 3, 0 }, { 53, 32, 1000, 3, 0 },
	{ 71, 32, 1000, 3, 0 }, { 95, 32, 1000, 3, 1 },
};

// victory: a jaunty sea-shanty style fanfare (original tune), quarter note = 400 ms
static const Music snd_victory[] =
{
	{ G4, _8th, 1600, 20, 0 }, { C5, _8th, 1600, 20, 0 }, { E5, _8th, 1600, 20, 0 },
	{ G5, quarter, 1600, 20, 0 }, { E5, _8th, 1600, 20, 0 }, { G5, _8th, 1600, 20, 0 },
	{ C6, half, 1600, 20, 0 }, { 0, quarter, 1600, 0, 0 },
	{ A5, _8th, 1600, 20, 0 }, { G5, _8th, 1600, 20, 0 }, { F5, _8th, 1600, 20, 0 },
	{ E5, _8th, 1600, 20, 0 }, { D5, quarter, 1600, 20, 0 }, { G5, quarter, 1600, 20, 0 },
	{ C6, half, 1600, 40, 1 },
};

/// start playing a song (interrupt-safe: the TIM7 handler is held off with Music_ON = 0)
static void sound_play ( const Music *song, int count )
{
	Music_ON = 0;
	for (int i = 0; i < count; i++)
		Song[i] = song[i];
	Vibrato_Rate = 0x7FFFFFFF; // keep the lab 6 vibrato from retuning our notes
	INDEX     = 0;
	COUNT     = 0;
	TONE      = 0;
	Save_Note = Song[0].note;
	Music_ON  = 1;
}

#define SOUND(s) sound_play((s), (int)(sizeof(s) / sizeof((s)[0])))

/// true while a song is still playing
static bool sound_busy ( void )
{
	if (!Music_ON)
		return false;
	return !(Song[INDEX].end && COUNT >= Song[INDEX].tempo / Song[INDEX].size);
}

/// called every ms: turn the speaker off once the song is over
static void sound_service ( void )
{
	if (Music_ON && !sound_busy())
	{
		Music_ON = 0;
		GPIOD->BSRR = (1u << (0 + 16)); // PD0 (speaker) low
	}
}

/* ========================================================================== */
/* Inputs                                                                      */
/* ========================================================================== */

// runs every ms from timer_step. grabs switches, buttons and pots then moves the cursor
extern void input_poll ( void )
{

	// poll the switches
	poll_switches();

	// poll the push buttons
	poll_buttons();

	// poll the potentiometers
	poll_potentiometers();

	// turn the switches / potentiometers into a cursor
	update_cursor();

	// done
	return;
}

// just reads the slide switches, sw0 picks horizontal or vertical map
static void poll_switches ( void )
{

	// store the state of the switches in device_state.sw
	device_state.sw = (unsigned short)(SWITCH_IDR & 0xFFFFu);

	// done
	return;
}

/// debounce one button; sets *level to the stable state and *event on each new press
static void debounce ( bool raw, bool *level, bool *event, int *count )
{
	if (raw == *level)
		*count = 0;
	else if (++(*count) >= DEBOUNCE_MS)
	{
		*level = raw;
		*count = 0;
		if (raw)
			*event = true;
	}
}

// debounce pc10 and pc11. a press sets an event flag so the game only sees it once
static void poll_buttons ( void )
{
	static int  count10, count11;
	static bool level10, level11;
	unsigned int idr = BUTTON_IDR;
	bool raw10 = (((idr >> BUTTON_FIRE_BIT)  & 1u) == BUTTON_ACTIVE_LEVEL);
	bool raw11 = (((idr >> BUTTON_CLEAR_BIT) & 1u) == BUTTON_ACTIVE_LEVEL);
	bool ev10 = false, ev11 = false;

	debounce(raw10, &level10, &ev10, &count10);
	debounce(raw11, &level11, &ev11, &count11);

	device_state.pc10 = level10;
	device_state.pc11 = level11;
	if (ev10) device_state.pc10_event = true;
	if (ev11) device_state.pc11_event = true;

	// done
	return;
}

/// one blocking ADC1 conversion (about 1 us)
static unsigned short adc_read ( int channel )
{
	int guard = 2000;
	ADC1->SQR3 = (unsigned int)channel;   // single conversion of this channel
	ADC1->CR2 |= (1u << 30);              // SWSTART
	while (!(ADC1->SR & (1u << 1)) && --guard) // wait for EOC
		;
	return (unsigned short)(ADC1->DR & 0xFFFu); // reading DR clears EOC
}

static void poll_potentiometers ( void )
{
	static int filtered[3] = { -1, -1, -1 };

	// iterate through each potentiometer and store the (smoothed) value in device_state._pa
	for (int i = 0; i < 3; i++)
	{
		int raw = adc_read(1 + i); // PA1 -> ch1, PA2 -> ch2, PA3 -> ch3
		if (filtered[i] < 0)
			filtered[i] = raw;
		else
			filtered[i] += (raw - filtered[i]) / 4; // simple low-pass against noise
		device_state._pa[i] = (unsigned short)filtered[i];
	}

	// done
	return;
}

/// turn a raw pot value into 0..n-1; the previous index 'cur' only changes when
/// the pot moves HYSTERESIS counts past the edge of its cell (no jitter)
static int quantize ( int raw, int n, int cur, bool invert )
{
	if (invert)
		raw = 4095 - raw;
	int idx = (raw * n) >> 12;
	if (idx >= n) idx = n - 1;
	if (idx <  0) idx = 0;
	if (cur < 0 || cur >= n)
		return idx;
	int lo = (cur * 4096) / n;
	int hi = ((cur + 1) * 4096) / n;
	if (raw < lo - POT_HYSTERESIS || raw >= hi + POT_HYSTERESIS)
		return idx;
	return cur;
}

static void update_cursor ( void )
{
	bool vertical = (device_state.sw & SW_MAP_SELECT) != 0;
	int  rows = vertical ? 2 : 3;
	int  cols = vertical ? 16 : 8;

	// switching maps changes the grid size: forget the old position
	if (vertical != cursor.vertical)
	{
		cursor.vertical = vertical;
		cursor.row = -1;
		cursor.col = -1;
	}
	cursor.col = quantize(device_state._pa[0], cols, cursor.col, POT_X_INVERT);
	cursor.row = quantize(device_state._pa[1], rows, cursor.row, POT_Y_INVERT);

	// done
	return;
}

/* ========================================================================== */
/* Map helpers                                                                 */
/* ========================================================================== */

// pointer to one segment in a map (horizontal or vertical)
static unsigned char *map_cell ( map *m, const cell_ref *ref )
{
	return ref->vertical ? &m->vertical[ref->row][ref->col]
	                     : &m->horizontal[ref->row][ref->col];
}

/// Which segments does a boat of 'len' segments cover at the cursor?
/// Single: the cursor segment. Double: horizontal map -> the cursor segment and
/// its right neighbour; vertical map -> the upper and lower segment of the
/// cursor's column (one vertical line). Returns the number of cells (len).
static int cursor_cells ( int len, cell_ref out[2] )
{
	bool vertical = cursor.vertical;
	int  row = cursor.row;
	int  col = cursor.col;

	// defensive clamp (the cursor is -1 until the first pot reading)
	if (col < 0) col = 0;
	if (row < 0) row = 0;

	if (len >= 2)
	{
		if (vertical)
		{
			out[0] = (cell_ref){ true, 0, col };
			out[1] = (cell_ref){ true, 1, col };
		}
		else
		{
			if (col > 6) col = 6; // need room for the right neighbour
			out[0] = (cell_ref){ false, row, col };
			out[1] = (cell_ref){ false, row, col + 1 };
		}
		return 2;
	}

	out[0] = (cell_ref){ vertical, row, col };
	return 1;
}

/// number of segments set in a map
static int map_count ( const map *m )
{
	int n = 0;
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 8; c++)
			n += m->horizontal[r][c] ? 1 : 0;
	for (int r = 0; r < 2; r++)
		for (int c = 0; c < 16; c++)
			n += m->vertical[r][c] ? 1 : 0;
	return n;
}

/// Build the picture to show: one value (STILL / MISS / HIT / CURSOR) per segment.
static void build_view ( map *out )
{
	memset(out, 0, sizeof(*out));

	int p = disp.player;
	if (p < 0 || p >= PLAYER_QUANTITY)
		p = PLAYER_A;
	const map *ship = &players[p].maps[SHIP];
	const map *shot = &players[p].maps[SHOT];
	bool ships = (disp.view == VIEW_SHIPS);

	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 8; c++)
			out->horizontal[r][c] = ships ? (ship->horizontal[r][c] ? HIT : STILL)
			                              : (shot->horizontal[r][c] ? (ship->horizontal[r][c] ? HIT : MISS) : STILL);
	for (int r = 0; r < 2; r++)
		for (int c = 0; c < 16; c++)
			out->vertical[r][c] = ships ? (ship->vertical[r][c] ? HIT : STILL)
			                            : (shot->vertical[r][c] ? (ship->vertical[r][c] ? HIT : MISS) : STILL);

	// the cursor (blinks on top of whatever is there)
	int n = disp.cursor_len;
	if (n > 0)
	{
		cell_ref cells[2];
		n = cursor_cells(n, cells);
		for (int i = 0; i < n; i++)
			*map_cell(out, &cells[i]) = CURSOR;
	}
}

/* ========================================================================== */
/* Display                                                                     */
/* ========================================================================== */

/// segment pattern (1 = segment on) for a character; unknown characters are blank
static unsigned char glyph ( char ch )
{
	if (ch >= 'a' && ch <= 'z')
		ch = (char)(ch - 'a' + 'A');
	if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
	    ch == '-' || ch == '=' || ch == '_' || ch == '.')
		return (unsigned char)~_7SEG_ASCII[(unsigned char)ch]; // table is active low
	return 0;
}

/// Turn a map picture into segment bit masks per digit position (0 = leftmost).
///   full[p] : segments lit 100% of the time
///   dim[p]  : segments lit 50% of the time (PWM)
extern void draw_board ( const map *_map, unsigned char full[8], unsigned char dim[8] )
{

	// initialized data
	bool should_blink = ( (device_state.time / BLINK_MS) % 2 == 0 );
	static const unsigned char horizontal_seg[3] = { SEG7_TOP, SEG7_MIDDLE, SEG7_BOTTOM };

	for (int p = 0; p < 8; p++)
	{
		full[p] = 0;
		dim[p]  = 0;
	}

	// one closure-free helper for all segments
	#define APPLY(value, seg, p)                                                  \
		do {                                                                      \
			switch (value)                                                        \
			{                                                                     \
				case STILL:  break;                                               \
				case HIT:    full[p] |= (seg); break;                             \
				case MISS:   dim[p]  |= (seg); break;                             \
				case CURSOR: if (should_blink) full[p] |= (seg); break;           \
				default: break;                                                   \
			}                                                                     \
		} while (0)

	// draw the horizontal segments: top / middle / bottom of each digit
	for (int p = 0; p < 8; p++)
		for (int r = 0; r < 3; r++)
			APPLY(_map->horizontal[r][p], horizontal_seg[r], p);

	// draw the vertical segments: two per digit per row (left = even index, right = odd index)
	for (int p = 0; p < 8; p++)
	{
		APPLY(_map->vertical[0][2 * p],     SEG7_TOP_LEFT,     p);
		APPLY(_map->vertical[0][2 * p + 1], SEG7_TOP_RIGHT,    p);
		APPLY(_map->vertical[1][2 * p],     SEG7_BOTTOM_LEFT,  p);
		APPLY(_map->vertical[1][2 * p + 1], SEG7_BOTTOM_RIGHT, p);
	}

	#undef APPLY

	// done
	return;
}

/// Static text (left aligned) or one frame of a scrolling marquee.
static void draw_text ( unsigned char full[8], bool scroll )
{
	unsigned len = disp.len;
	unsigned offset = 0;
	if (scroll)
		offset = ((device_state.time - disp.t0) / MARQUEE_STEP_MS) % (len + 8);

	for (int p = 0; p < 8; p++)
	{
		int idx = scroll ? (int)offset + p - 8 : p; // marquee: text enters from the right
		full[p] = (idx >= 0 && (unsigned)idx < len) ? glyph(disp.text[idx]) : 0;
	}

	// done
	return;
}

/// Write one digit (position 0 = leftmost = hardware digit 7). The digit
/// latches keep the value, so we only write when something changed.
static void write_digit ( int position, unsigned char bits )
{
	static int last[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };

	if (last[position] == bits)
		return;
	last[position] = bits;

	// select line low + segments (common anode: segment on = 0), then all selects high to latch
	GPIOE->ODR = (0xFF00u | (unsigned char)~bits) & ~(1u << ((7 - position) + 8));
	GPIOE->ODR |= 0xFF00u;
}

/// Build and output one display frame. Called every millisecond.
static void render_frame ( void )
{
	unsigned char full[8] = { 0 };
	unsigned char dim[8]  = { 0 };

	switch (disp.mode)
	{
		case DISP_TEXT:
			draw_text(full, false);
			break;
		case DISP_MARQUEE:
			draw_text(full, true);
			break;
		case DISP_MAP:
		{
			map view;
			build_view(&view);
			draw_board(&view, full, dim);
			break;
		}
		case DISP_BLANK:
		default:
			break;
	}

	// PWM: the dim segments are on for half of every 10 ms frame (50% brightness)
	bool dim_on = (device_state.time % PWM_PERIOD_MS) < (PWM_PERIOD_MS / 2);
	for (int p = 0; p < 8; p++)
		write_digit(p, (unsigned char)(full[p] | (dim_on ? dim[p] : 0)));

	// done
	return;
}

extern void timer_step ( void )
{

	// increment the time
	device_state.time++;

	// nothing else until the hardware has been set up
	if (!initialized)
		return;

	// inputs, sound, then the picture
	input_poll();
	sound_service();
	render_frame();

	// done
	return;
}

/* ========================================================================== */
/* What the game tells the display to show                                     */
/* ========================================================================== */

/// show text; scroll = true makes it a looping marquee (use for > 8 characters)
static void show_text ( const char *text, bool scroll )
{
	disp.mode = DISP_BLANK; // blank while the buffer changes
	unsigned n = 0;
	while (text[n] && n < sizeof(disp.text) - 1)
	{
		disp.text[n] = text[n];
		n++;
	}
	disp.len  = n;
	disp.t0   = device_state.time;
	disp.mode = scroll ? DISP_MARQUEE : DISP_TEXT;
}

/// show a player's boats (VIEW_SHIPS) or the shots fired at a player (VIEW_SHOTS)
static void show_map ( view_kind_e view, int player_index, int cursor_len )
{
	disp.mode = DISP_BLANK;
	disp.view       = view;
	disp.player     = player_index;
	disp.cursor_len = cursor_len;
	disp.mode       = DISP_MAP;
}

/// green LED = player 1 active, blue LED = player 2 active (-1 = none)
static void show_player_led ( int player_index )
{
	unsigned int set = 0;
	if (player_index == PLAYER_A) set = (1u << 12); // LD4 green
	if (player_index == PLAYER_B) set = (1u << 15); // LD6 blue
	GPIOD->BSRR = ((1u << 12) | (1u << 15)) << 16 | set;
}

/* ========================================================================== */
/* Game flow helpers                                                           */
/* ========================================================================== */

// switch states and restart the timer. also tosses any old button presses
static void goto_state ( int next )
{
	state    = next;
	phase    = 0;
	phase_t0 = device_state.time;

	// forget button presses made before this state started
	device_state.pc10_event = false;
	device_state.pc11_event = false;
}

// has it been this many ms since the phase started?
static bool elapsed ( unsigned ms )
{
	return (device_state.time - phase_t0) >= ms;
}

// go to the next step inside a state
static void next_phase ( void )
{
	phase++;
	phase_t0 = device_state.time;
}

/// true once per button press
// checks a button flag and clears it so one press only counts once
static bool consume ( volatile bool *event )
{
	return __atomic_exchange_n(event, false, __ATOMIC_SEQ_CST);
}

// wipe both players maps for a new game
static void reset_game ( void )
{
	memset(players, 0, sizeof(players));
	place_step = 0;
	winner     = PLAYER_A;
}

// call once from main after the gpio / adc / timers are set up
extern void battleship_init ( void )
{

	// sample the ADC for longer (15 cycles) on the pot channels 1..3
	ADC1->SMPR2 |= (1u << 3) | (1u << 6) | (1u << 9);

	// we run our own marquee and sound: switch off the lab 11 demo scroller and vibrato
	Animate_On   = 0;
	Music_ON     = 0;
	Vibrato_Rate = 0x7FFFFFFF;

	// first pot reading so the cursor starts in a valid place
	poll_switches();
	poll_potentiometers();
	update_cursor();

	reset_game();
	goto_state(STATE_START);
	initialized = true;
}

// main loop calls this over and over, it just runs the current state
extern void game_logic ( void )
{

	// update: the current state's function does its work and picks the next state
	if (state >= 0 && state < (int)(sizeof(_pfn_states) / sizeof(_pfn_states[0])))
		_pfn_states[state]();
	else
		goto_state(STATE_START); // unknown state -> reset

	// done
	return;
}

/* ========================================================================== */
/* Game states                                                                 */
/* ========================================================================== */

// title screen: scroll the name, wait for pc10
void state_start ( void )
{
	switch (phase)
	{
		// title: scroll the name of the game
		case 0:
			reset_game();
			show_player_led(-1);
			show_text("BATTLESHIP    PRESS BUTTON TO START    ", true);
			SOUND(snd_start);
			next_phase();
			break;

		// wait for PC10
		case 1:
			if (consume(&device_state.pc10_event))
				goto_state(STATE_P1_PLACE);
			break;
	}

	// done
	return;
}

/// Boat placement for one player. 3 single segment boats, then 2 double segment boats.
/// The placing player's boats are shown at 100%, the cursor (or the two segments a
/// double boat would cover) blinks. next = the state that follows.
static void place_boats ( int who, int next )
{
	cell_ref cells[2];

	switch (phase)
	{
		// banner (hides the boats of the previous player) -- wait for PC10
		case 0:
			memset(&players[who].maps[SHIP], 0, sizeof(map));
			players[who].boats = 0;
			place_step = 0;
			show_player_led(who);
			show_text(who == PLAYER_A ? "PLAYER 1 PLACE YOUR BOATS    PRESS BUTTON    "
			                          : "PLAYER 2 PLACE YOUR BOATS    PRESS BUTTON    ", true);
			next_phase();
			break;

		case 1:
			if (consume(&device_state.pc10_event))
			{
				show_map(VIEW_SHIPS, who, 1);
				next_phase();
			}
			break;

		// placing boats
		case 2:
			// PC11: clear my boats and start over
			if (consume(&device_state.pc11_event))
			{
				memset(&players[who].maps[SHIP], 0, sizeof(map));
				players[who].boats = 0;
				place_step = 0;
				show_map(VIEW_SHIPS, who, 1);
				SOUND(snd_invalid);
			}

			// PC10: place the boat under the cursor
			if (consume(&device_state.pc10_event))
			{
				int len = (place_step < BOATS_SINGLE) ? 1 : 2;  // first 3 are singles, last 2 are doubles
				int n = cursor_cells(len, cells);
				bool free_spot = true;  // every spot the boat needs has to be open
				for (int i = 0; i < n; i++)
					if (*map_cell(&players[who].maps[SHIP], &cells[i]))
						free_spot = false;

				if (!free_spot)
				{
					SOUND(snd_invalid); // already a boat there
				}
				else
				{
					for (int i = 0; i < n; i++)
						*map_cell(&players[who].maps[SHIP], &cells[i]) = 1;
					players[who].boats += n;  // keeping count of boat pieces for the win check
					place_step++;
					SOUND(snd_place);

					if (place_step >= BOATS_SINGLE + BOATS_DOUBLE)
					{
						// all boats down: show the finished layout for a moment
						show_map(VIEW_SHIPS, who, 0);
						next_phase();
					}
					else
					{
						show_map(VIEW_SHIPS, who, (place_step < BOATS_SINGLE) ? 1 : 2);
					}
				}
			}
			break;

		// show the finished layout, then hand over
		case 3:
			if (elapsed(1500))
				goto_state(next);
			break;
	}
}

// p1 places first, then p2
void state_p1_place ( void )
{
	place_boats(PLAYER_A, STATE_P2_PLACE);
}

// p2 places, then p1 gets the first shot
void state_p2_place ( void )
{
	place_boats(PLAYER_B, STATE_P1_TURN);
}

/// One shot by 'shooter' at the other player.
///   phase 0: "P1 TURN"   phase 1: score   phase 2: aim (cursor blinks over the shot map)
///   phase 3: where it landed   phase 4: "HIT" / "MISS"   then next turn or the result
static void take_turn ( int shooter, int next_turn )
{
	int defender = (shooter == PLAYER_A) ? PLAYER_B : PLAYER_A;
	cell_ref cells[2];

	switch (phase)
	{
		case 0:
			show_player_led(shooter);
			show_text(shooter == PLAYER_A ? "P1 TURN" : "P2 TURN", false);
			next_phase();
			break;

		// score: hits made by player 1 / player 2, e.g. "1=3 2=2"
		case 1:
			if (elapsed(1000))
			{
				char score[8] = "1=0 2=0";
				score[2] = (char)('0' + (BOATS_TOTAL - players[PLAYER_B].boats)); // hits by player 1
				score[6] = (char)('0' + (BOATS_TOTAL - players[PLAYER_A].boats)); // hits by player 2
				show_text(score, false);
				next_phase();
			}
			break;

		case 2:
			if (elapsed(1000))
			{
				device_state.pc10_event = false; // ignore presses made during the banners
				show_map(VIEW_SHOTS, defender, 1);
				next_phase();
			}
			break;

		// aiming: PC10 fires at the cursor segment
		case 3:
			if (consume(&device_state.pc10_event))
			{
				cursor_cells(1, cells);
				unsigned char *shot = map_cell(&players[defender].maps[SHOT], &cells[0]);
				unsigned char *ship = map_cell(&players[defender].maps[SHIP], &cells[0]);

				if (*shot)
				{
					SOUND(snd_invalid); // already shot there: try again
				}
				else
				{
					*shot = 1;
					last_was_hit = (*ship != 0);  // hit if theres a boat there
					if (last_was_hit)
						players[defender].boats--;
					if (last_was_hit)
						SOUND(snd_explosion); // boom
					else
						SOUND(snd_splash);    // splash
					show_map(VIEW_SHOTS, defender, 0); // result without the cursor
					next_phase();
				}
			}
			break;

		// let the player see where the shot landed
		case 4:
			if (elapsed(900))
			{
				show_text(last_was_hit ? "HIT" : "MISS", false);
				next_phase();
			}
			break;

		// then: game over, or the other player's turn
		case 5:
			if (elapsed(1300))
			{
				if (players[defender].boats <= 0)  // no boats left = shooter wins
				{
					winner = shooter;
					goto_state(STATE_RESULT);
				}
				else
				{
					goto_state(next_turn);
				}
			}
			break;
	}
}

// p1 shoots, then p2
void state_p1_turn ( void )
{
	take_turn(PLAYER_A, STATE_P2_TURN);
}

// p2 shoots, then back to p1
void state_p2_turn ( void )
{
	take_turn(PLAYER_B, STATE_P1_TURN);
}

// game over: play the song, pc10 starts a new game
void state_result ( void )
{
	switch (phase)
	{
		case 0:
			show_player_led(winner);
			show_text(winner == PLAYER_A ? "GAME OVER    PLAYER 1 WINS    PRESS BUTTON    "
			                             : "GAME OVER    PLAYER 2 WINS    PRESS BUTTON    ", true);
			SOUND(snd_victory);
			next_phase();
			break;

		// replay the song every few seconds until PC10 starts a new game
		case 1:
			if (!sound_busy() && elapsed(4000))
			{
				SOUND(snd_victory);
				phase_t0 = device_state.time;
			}
			if (consume(&device_state.pc10_event))
				goto_state(STATE_START);
			break;
	}

	// done
	return;
}
