#include "chords.h"
#include "config_manager.h"
#include "key_history.h"
#include "postponer.h"
#include "utils.h"

typedef enum {
    HistoryEventType_Key,
    HistoryEventType_Chord,
} history_event_type_t;

typedef struct {
    const chord_def_t *chord;
} ATTR_PACKED previous_chord_event_type_t;

typedef struct {
    history_event_type_t eventType;
    union {
        const key_state_t *key;
        previous_chord_event_type_t chord;
    } event;
    uint32_t timestamp;
    bool multiTapBroken : 1;
    uint8_t multiTapCount : 7;
} ATTR_PACKED previous_event_type_t;


previous_event_type_t lastPress;

void KeyHistory_RecordPress(const key_state_t *keyState)
{
    const bool isMultitap = 
        lastPress.eventType == HistoryEventType_Key 
        && keyState == lastPress.event.key
        && !lastPress.multiTapBroken
        && CurrentPostponedTime < lastPress.timestamp + Cfg.DoubletapTimeout;

    lastPress = (previous_event_type_t){
        .eventType = HistoryEventType_Key,
        .event = { .key = keyState },
        .timestamp = CurrentPostponedTime,
        .multiTapBroken = false,
        .multiTapCount = 1 + (isMultitap ? lastPress.multiTapCount : 0),
    };
}

void KeyHistory_RecordChordPress(const chord_def_t *chord)
{
    const bool isSameChord = 
        lastPress.eventType == HistoryEventType_Chord
        && lastPress.event.chord.chord == chord;

    const bool isMultitap = 
        isSameChord
        && !lastPress.multiTapBroken
        && CurrentPostponedTime < lastPress.timestamp + Cfg.DoubletapTimeout;
    
    lastPress = (previous_event_type_t) {
        .eventType = HistoryEventType_Chord,
        .event.chord = {
            .chord = chord,
        },
        .timestamp = CurrentPostponedTime,
        .multiTapBroken = false,
        .multiTapCount = 1 + (isMultitap ? lastPress.multiTapCount : 0),
    };
}

void KeyHistory_RecordRelease(const key_state_t *keyState)
{
    if (lastPress.eventType == HistoryEventType_Key) {
        if (keyState != lastPress.event.key) {
            lastPress.multiTapBroken = true;
        }
    }
    else if (lastPress.eventType == HistoryEventType_Chord) {
        uint8_t keyId = Utils_KeyStateToKeyId(keyState);
        bool breaksMulti = true;
        for (uint8_t i = 0; i < lastPress.event.chord.chord->keyCount; ++i) {
            if (lastPress.event.chord.chord->keys[i] == keyId ) {
                    breaksMulti = false;
                    break;
            }
        }
        lastPress.multiTapBroken |= breaksMulti;
    }
}

bool KeyHistory_WasLastDoubletap()
{
    return lastPress.multiTapCount % 2 == 0;
}

bool KeyHistory_WasLastMultitap()
{
    return lastPress.multiTapCount > 1;
}

uint32_t KeyHistory_GetLastActivationTime() {
    return lastPress.timestamp;
}