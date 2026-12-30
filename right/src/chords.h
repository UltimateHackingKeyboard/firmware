#ifndef __CHORDS_H__
#define __CHORDS_H__

// Includes:

#include "key_action.h"

// Macros:

#define MAX_CHORD_KEYS 5

// Typedefs:

typedef enum {
    ChordResolution_Wait,
    ChordResolution_Failed,
    ChordResolution_Resolved,
} chord_resolution_t;

typedef enum {
    ChordChamberType_None,
    ChordChamberType_Filler,
    ChordChamberType_Carrier,
} chord_chamber_type_t;

typedef uint8_t chord_keys_t[MAX_CHORD_KEYS];

typedef struct {
    // Chord definition
    layer_id_t layer;
    chord_keys_t keys;
    key_action_t action;
    uint8_t carrierKey;
    uint8_t keyCount : 3;
} ATTR_PACKED chord_def_t;

// Variables:

extern uint8_t Chords_Count;

// Functions:

bool Chords_TryAddChord(layer_id_t layer, chord_keys_t keys, uint8_t keyCount, key_action_t *action);
void Chords_ResetChords();

chord_resolution_t Chords_DetectChord(const chord_def_t **out_matchedChord, layer_id_t layer, bool isLastChance);
void Chords_ChamberChord(const chord_def_t *chordToChamber);
chord_chamber_type_t Chords_GetChamberedChordAction(const chord_def_t **chord, const key_state_t * keyState);

#endif
