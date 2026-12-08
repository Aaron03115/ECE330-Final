/**
 * Battleship (ECE 330L final project) - public interface
 *
 * @file tmpl.h
 *
 * Template by Jacob Smith, completed game logic / display / sound added.
 */

#ifndef TMPL_H
#define TMPL_H

// headers
#include <stdbool.h>
#include <stddef.h>
#include "main.h"
#include "seg7.h"

// enumeration definitions

/// the two players
enum player_e
{
	PLAYER_A,        // <- 0
	PLAYER_B,        // <- 1
	PLAYER_QUANTITY, // <- 2
};

/// how one segment of the map is drawn on the 7 segment displays
enum map_segment_e
{
	STILL,  // < off (empty / not shot yet)
	MISS,   // < 50% brightness (a shot that missed)
	HIT,    // < 100% brightness (a hit, or a boat when placing boats)
	CURSOR, // < blinking (the selector)
};

/// the two maps kept for each player
enum map_type_e
{
	SHIP,                // < where this player's boats are (1 = boat)
	SHOT,                // < where the opponent has shot at this player (1 = shot)
	MAP_TYPE_QUANTITY,
};

/// the game states
enum game_state_e
{
	STATE_START,
	STATE_P1_PLACE,
	STATE_P2_PLACE,
	STATE_P1_TURN,
	STATE_P2_TURN,
	STATE_RESULT,
};

/// bit positions of each segment inside one 7 segment digit (matches seg7.c)
enum seg7_segments_e
{
	SEG7_TOP          = (1 << 0),
	SEG7_TOP_RIGHT    = (1 << 1),
	SEG7_BOTTOM_RIGHT = (1 << 2),
	SEG7_BOTTOM       = (1 << 3),
	SEG7_BOTTOM_LEFT  = (1 << 4),
	SEG7_TOP_LEFT     = (1 << 5),
	SEG7_MIDDLE       = (1 << 6),
	SEG7_DOT          = (1 << 7),
};

// structure definitions

/// One map. horizontal[row][col]: 3 rows (top / middle / bottom segment) x 8 digits.
///          vertical[row][col]  : 2 rows (upper / lower segments) x 16 (2 per digit: left, right).
typedef struct
{
	unsigned char horizontal[3][8];
	unsigned char vertical[2][16];
} map;

/// One player. 'boats' counts boat segments still afloat (7 at the start of a game).
typedef struct
{
	int boats;
	map maps[MAP_TYPE_QUANTITY];
} player;

typedef void (fn_state) ( void );

// function declarations

/// Call once from main() after the GPIO / ADC / TIM7 setup is done.
extern void battleship_init ( void );

/// Call repeatedly from the main loop: runs the game state machine.
extern void game_logic ( void );

/// Call once per millisecond from the SysTick handler: input, display, sound.
extern void timer_step ( void );

/// Poll switches, buttons and potentiometers (called by timer_step).
extern void input_poll ( void );

#endif /* TMPL_H */
