#include "pairing_screen.h"
#include "keyboard/oled/widgets/widgets.h"
#include "keyboard/oled/screens/screen_manager.h"
#include "keyboard/oled/oled.h"
#include "keyboard/oled/oled_buffer.h"
#include "logger.h"
#include "lufa/HIDClassCommon.h"
#include "bt_conn.h"
#include "screen_manager.h"
#include "key_action.h"
#include "macros/status_buffer.h"
#include "ledmap.h"
#include "keymap_pairing.h"
#include "event_scheduler.h"
#include "timer.h"

static widget_t splitterWidget;
static widget_t questionLine;
static widget_t answerLine;

widget_t* PairingScreen;

bool InteractivePairingInProgress = false;

static uint8_t passwordCharCount = 0;
static uint8_t password[PASSWORD_LENGTH];
static char passwordTextBuffer[2*PASSWORD_LENGTH] = { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', '\0'};

static void deactivateKeymap() {
    Keymap_DeactivatePairingKeymap();
    Ledmap_ResetTemporaryLedBacklightingMode();
}

static void activateKeymap() {
    Keymap_ActivatePairingKeymap();
    Ledmap_SetTemporaryLedBacklightingMode(BacklightingMode_Numpad);
    Ledmap_UpdateBacklightLeds();
}

// Bt callbacks run in the bt thread, so the keymap switch itself is handed over to the main thread.
static void requestKeymapUpdate() {
    EventScheduler_Reschedule(Timer_GetCurrentTime(), EventSchedulerEvent_UpdatePairingKeymap, "Pairing keymap update");
}

void PairingScreen_UpdateKeymap(void) {
    if (InteractivePairingInProgress) {
        activateKeymap();
    } else {
        deactivateKeymap();
    }
}

static void updatePasswordText(void)
{
    for (uint8_t i = 0; i < PASSWORD_LENGTH; i++) {
        if (i < passwordCharCount) {
            passwordTextBuffer[i*2] = '0'+password[i];
        } else {
            passwordTextBuffer[i*2] = '_';
        }
    }

    TextWidget_SetText(&answerLine, passwordTextBuffer);
    Oled_RequestRedraw();
}

unsigned int computePassword(void)
{
    unsigned int res = 0;
    for (uint8_t i = 0; i < PASSWORD_LENGTH; i++) {
        res = res*10 + password[i];
    }
    return res;
}

static void registerPasswordDigit(uint8_t digit)
{
    if (passwordCharCount < PASSWORD_LENGTH) {
        password[passwordCharCount++] = digit;
    }

    updatePasswordText();

    if (passwordCharCount == PASSWORD_LENGTH) {
        num_comp_reply(computePassword());
    }
}

void PairingScreen_Feedback(const char* message)
{
    InteractivePairingInProgress = false;
    NotifyPrintf("%s", message);
    requestKeymapUpdate();
}

const rgb_t* PairingScreen_ActionColor(key_action_t* action) {
    static const rgb_t black = { 0, 0, 0 };
    static const rgb_t green = { 0, 0xff, 0 };
    static const rgb_t red = { 0xff, 0, 0 };

    if (
            action->type != KeyActionType_Keystroke
            || action->keystroke.keystrokeType != KeystrokeType_Basic
            || action->keystroke.modifiers != 0
    ) {
        return &black;
    }

    switch (action->keystroke.scancode) {
        // Numbers are green
        case HID_KEYBOARD_SC_1_AND_EXCLAMATION ... HID_KEYBOARD_SC_9_AND_OPENING_PARENTHESIS:
        case HID_KEYBOARD_SC_0_AND_CLOSING_PARENTHESIS:
        case HID_KEYBOARD_SC_KEYPAD_1_AND_END ... HID_KEYBOARD_SC_KEYPAD_9_AND_PAGE_UP:
        case HID_KEYBOARD_SC_KEYPAD_0_AND_INSERT:
            return &green;
        // Control keys (esc, backspace) are red
        case HID_KEYBOARD_SC_ESCAPE:
        case HID_KEYBOARD_SC_DELETE:
        case HID_KEYBOARD_SC_BACKSPACE:
            return &red;
        // Everything else is black
        default:
            return &black;
    }
}

void PairingScreen_RegisterScancode(uint8_t scancode)
{
    switch (scancode)
    {
        case HID_KEYBOARD_SC_ESCAPE:
            num_comp_reply(-1);
            break;
        case HID_KEYBOARD_SC_DELETE:
        case HID_KEYBOARD_SC_BACKSPACE:
            passwordCharCount--;
            updatePasswordText();
            break;
        case HID_KEYBOARD_SC_1_AND_EXCLAMATION ... HID_KEYBOARD_SC_9_AND_OPENING_PARENTHESIS:
            registerPasswordDigit(scancode - HID_KEYBOARD_SC_1_AND_EXCLAMATION+1);
            break;
        case HID_KEYBOARD_SC_0_AND_CLOSING_PARENTHESIS:
            registerPasswordDigit(0);
            break;
        case HID_KEYBOARD_SC_KEYPAD_1_AND_END ... HID_KEYBOARD_SC_KEYPAD_9_AND_PAGE_UP:
            registerPasswordDigit(scancode - HID_KEYBOARD_SC_KEYPAD_1_AND_END+1);
            break;
        case HID_KEYBOARD_SC_KEYPAD_0_AND_INSERT:
            registerPasswordDigit(0);
            break;
    }
}

void PairingScreen_AskForPassword(void)
{
    InteractivePairingInProgress = true;
    passwordCharCount = 0;
    updatePasswordText();
    ScreenManager_ActivateScreen(ScreenId_Pairing);
    requestKeymapUpdate();
}

void PairingScreen_Init(void)
{
    questionLine = TextWidget_Build(&JetBrainsMono16, "Pairing code:");
    answerLine = TextWidget_Build(&JetBrainsMono16, passwordTextBuffer);
    splitterWidget = SplitterWidget_BuildVertical(&questionLine, &answerLine, (DISPLAY_HEIGHT-DISPLAY_SHIFTING_MARGIN)/2, false);
    PairingScreen = &splitterWidget;
}
