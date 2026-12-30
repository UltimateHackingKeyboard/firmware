#include "chords.h"
#include "config_manager.h"
#include "event_scheduler.h"
#include "key_history.h"
#include "keymap.h"
#include "layer.h"
#include "macros/status_buffer.h"
#include "postponer.h"
#include "utils.h"

#define MAX_CHORDS_COUNT 64

// Not sure if this should be an enum or just macros.
typedef enum {
    ChordSearch_Partial = 0b01, // There was no exact match, but there were chords eligible with more keys
    ChordSearch_Exact = 0b10, // There was an exact match and no other potential matches
} chord_search_result_t;

chord_def_t Chords[MAX_CHORDS_COUNT];
uint8_t Chords_Count = 0;

const chord_def_t *chamberedChord = NULL;

static inline void sortKeys(chord_keys_t keys, uint8_t keyCount)
{
    // Some kind of bubblesort, I dunno, 5 keys max, don't care about optimal algorithm
    bool recheck = true;
    while ( recheck ) {
        recheck = false;
        for (uint8_t i = 0; i < keyCount - 1; ++i) {
            if (keys[i] > keys[i + 1] ) {
                uint8_t temp = keys[i];
                keys[i] = keys[i + 1];
                keys[i + 1] = temp;
                if (i < keyCount - 1) {
                    // If the keys we just switched were not the last keys, we need to go again.
                    recheck = true;
                }
            }
        }
    }
}

uint8_t findUsedKeys(chord_keys_t unusedKeys, uint8_t keyCount, const chord_def_t *chord) {
    uint8_t i = 0;
    uint8_t j = 0;
    while (i < keyCount && j < chord->keyCount) {
        while (i < keyCount && unusedKeys[i] < chord->keys[j]) {++i;}
        if (unusedKeys[i] == chord->keys[j]) {
            memmove(unusedKeys + i, unusedKeys + i + 1, keyCount-- - i);
        }
        while (j < chord->keyCount && chord->keys[j] < unusedKeys[i]) {++j;}
    }
    return keyCount;
}

void handleUpdateKeysOfDeletedChordOnLayer(layer_id_t layer, chord_keys_t keys, uint8_t keyCount) {
    for (uint8_t i = 0; i < Chords_Count; ++i) {
        if (Chords[i].layer < layer) continue;
        if (Chords[i].layer > layer && Chords[i].layer != LayerId_None) continue;
        if ((keyCount = findUsedKeys(keys, keyCount, &Chords[i])) == 0) break;
    }

    for (uint8_t i = 0; i < keyCount; ++i) {
        CurrentKeymap[layer][keys[i]/64][keys[i]%64].isPartOfChord = false;
    }
}

void handleUpdateKeysOfDeletedChord(layer_id_t layer, chord_keys_t keys, uint8_t keyCount) {
    if (layer == LayerId_None) {
        for (layer_id_t loopLayer = LayerId_Base; loopLayer < LayerId_Count; ++loopLayer) {
            handleUpdateKeysOfDeletedChordOnLayer(loopLayer, keys, keyCount);
        }
    }
    else {
        handleUpdateKeysOfDeletedChordOnLayer(layer, keys, keyCount);
    }
}

void markKeysAsPartsOfChord(chord_def_t *chord) {
    for (uint8_t i = 0; i < chord->keyCount; ++i) {
        if (chord->layer != LayerId_None) {
            CurrentKeymap[chord->layer][chord->keys[i]/64][chord->keys[i]%64].isPartOfChord = true;
        }
        else {
            for (layer_id_t j = 0; j < LayerId_Count; ++j) {
                CurrentKeymap[j][chord->keys[i]/64][chord->keys[i]%64].isPartOfChord = true;
            }
        }
    }
}


/*
Chords are stored sorted as follows:
First by layer, ascending to put the any layer (255) last
Then ascending by key count - ascending so we know that chord size within a layer's chords increases
Then by key id list, direction doesn't matter, only that they're sorted consistently
*/
static inline int16_t compareToChord(const chord_def_t *left, layer_id_t layer, uint8_t keyCount, const chord_keys_t keys) {
    // These could be collapsed and optimized more if we're willing to do union with a bitfield, but that's hacky
    if (left->layer != layer) {
        return (int16_t)left->layer - layer;
    }
    if (left->keyCount != keyCount) {
        return (int16_t)left->keyCount - keyCount;
    }
    return memcmp(left->keys, keys, keyCount);
}

/*
Search here is implemented as just iteration over the list.
One could do a binary search instead, for a minor speed increase.
I might do that later.
*/
bool Chords_TryAddChord(layer_id_t layer, chord_keys_t keys, uint8_t keyCount, key_action_t *action)
{
    const uint8_t carrier = keys[0];
    sortKeys(keys, keyCount);

    // Find a spot
    uint8_t i = 0;
    int16_t chordCmp = 1; // Initialize to not zero to not overwrite first on empty list
    while (i < Chords_Count && (chordCmp = compareToChord(&Chords[i], layer, keyCount, keys)) < 0) {++i;}

    if (chordCmp == 0) {
        // We already have the chord, erase or update, depending on provided action
        if (action->type == KeyActionType_None) {
            // Erase the chord
            memmove(&Chords[i], &Chords[i + 1], sizeof(chord_def_t) * (--Chords_Count - i));
            handleUpdateKeysOfDeletedChord(layer, keys, keyCount);
            return true;
        }
        // Just overwrite action, the rest of the chord is already in place
        Chords[i].action = *action;
        Chords[i].carrierKey = carrier;
        return true;
    }

    if (action->type == KeyActionType_None) {
        // We were told to remove it, but we don't have it, great success!
        return true;
    }

    // Check if there is room if we're not removing a chord
    if (action->type != KeyActionType_None && Chords_Count >= MAX_CHORDS_COUNT) {
        // No room
        return false;
    }

    // We do not have the chord, but we know where to put it now
    // Insert the chord.
    memmove(&Chords[i + 1], &Chords[i], sizeof(chord_def_t) * (Chords_Count++ - i));
    chord_def_t *chord = &Chords[i];
    memcpy(chord->keys, keys, MAX_CHORD_KEYS);
    chord->keyCount = keyCount;
    chord->layer = layer;
    chord->action = *action;
    chord->carrierKey = carrier;
    markKeysAsPartsOfChord(chord);
    return true;
}

// This function assumes that both lists of keys are sorted smallest to largest.
static bool isPartialOfChord(const chord_def_t *large, chord_keys_t keys, uint8_t keyCount)
{
    uint8_t i = 0, j = 0;
    for (; i < keyCount; ++i) {
        // We can skip keys in the chord to see if all the provided keys exist
        while (keys[i] > large->keys[j]) {
            ++j;
        }
        if (keys[i] != large->keys[j]) {
            // A provided key was not in the chord
            // The provided key cannot grow into the chord
            return false;
        }
        ++j;
    }
    return true;
}

// Again linear search, not binary
chord_search_result_t searchForChordAction(const chord_def_t **out_matchedChord, layer_id_t layer, chord_keys_t keys, uint8_t keyCount, bool noPartial)
{
    sortKeys(keys, keyCount);

    uint8_t i = 0;
    bool matched = false;
    bool partialMatched = false;
    
    while (true) {
        // First maybe find the chord
        if ( !matched ) {
            for (; i < Chords_Count; ++i) {
                int16_t chordCmp = compareToChord(&Chords[i], layer, keyCount, keys);
                if (chordCmp < 0) continue;
                if (chordCmp == 0) {
                    // We found the longest completed chord so far
                    *out_matchedChord = &Chords[i];
                    //Macros_SetStatusNum(i);
                    //Macros_SetStatusString("Matched!!!\n", NULL);
                    matched = true;
                    ++i;
                }
                break;
            }
        }
        
        // We now may have a match, but we can't return it yet.
        // We need to check if we have a potential for a longer chord
        // Because of the sort order of the chord list, all chords after this slot
        // with the same layer are same length or longer than the desired chord.
        
        // Now iterate until we get to the longer chords in the layer because
        // we want to see if there are potential matches in them
        if ( !noPartial && !partialMatched ) {
            while (i < Chords_Count && Chords[i].layer == layer && Chords[i].keyCount == keyCount) {++i;}

            // i is now at the first longer chord in the layer, or the first key in another layer, on at list's end
            // Now we look for potential matches with more keys
            while (i < Chords_Count && Chords[i].layer == layer) {
                if (isPartialOfChord(&Chords[i++], keys, keyCount)) {
                    // If we have a partial chord
                    partialMatched = true;
                }
            }
        }

        if (layer == LayerId_None) {
            break;
        }
        layer = LayerId_None;
    }

    return (matched ? ChordSearch_Exact : 0) | (partialMatched ? ChordSearch_Partial : 0);
}

void Chords_ResetChords() {
    Chords_Count = 0;
}

chord_resolution_t Chords_DetectChord(const chord_def_t **out_matchedChord, layer_id_t layer, bool isLastChance)
{
    if (chamberedChord != NULL) {
        return ChordResolution_Failed;
    }
    if (Cfg.Chords_MinimumIdleTime + KeyHistory_GetLastActivationTime() > Timer_GetCurrentTime()) {
        return ChordResolution_Failed;
    }

    chord_keys_t pressedKeys;
    uint8_t keyCount = PostponerQuery_GetLeadingContiguousPresses(pressedKeys, MAX_CHORD_KEYS, Cfg.Chords_Timeout);

    if (keyCount < 2) {
        if (isLastChance) return ChordResolution_Failed;
        return ChordResolution_Wait;
    }

    // Creeping up on the chord count rather than just checking the largest possible chord.
    // This solves the edge case where a chord which is a subset of another chord cannot trigger if anything
    // else is pressed before the chord timeout
    chord_search_result_t searchRes;
    const chord_def_t *largestMatch = NULL;
    for (uint8_t i = 2; i <= keyCount; ++i) {
        searchRes = searchForChordAction(&largestMatch, layer, pressedKeys, keyCount, isLastChance && i == keyCount);
        if (!(searchRes | ChordSearch_Partial)) {
            break;
        }
    }

    if (!isLastChance && searchRes | ChordSearch_Partial) {
        return ChordResolution_Wait;
    }

    if (largestMatch != NULL) {
        *out_matchedChord = largestMatch;
        return ChordResolution_Resolved;
    }

    return ChordResolution_Failed;
}

chord_resolution_t Chords_Driver(key_state_t *keyState, layer_id_t layer, const chord_def_t **out_matchedChord)
{
    return ChordResolution_Failed;
}

void Chords_ChamberChord(const chord_def_t *chordToChamber)
{
    chamberedChord = chordToChamber;
}

chord_chamber_type_t Chords_GetChamberedChordAction(const chord_def_t **out_chord, const key_state_t * keyState)
{
    if (chamberedChord == NULL) {
        return ChordChamberType_None;
    }
    const uint8_t keyId = Utils_KeyStateToKeyId(keyState);
    if ( keyId == chamberedChord->carrierKey ) {
        *out_chord = chamberedChord;
        chamberedChord = NULL;
        return ChordChamberType_Carrier;
    }
    return ChordChamberType_Filler;
}