/* XInput, the way games read an Xbox controller: the test plugs in a wired Xbox 360 pad (tests/xpadredir.py through
   QEMU's usb-redir) that holds A, RB, up and the left trigger with its sticks at fixed places. This program finds it
   as player 1, reads its state and its button presses (XInputGetKeystroke), sets its motors (the pad answers by
   letting go and holding B, and reports the strengths it got as its triggers and its ring's number as the left
   stick's X), and turns XInput off and on as a game does when it goes to the background. */
#include <stdio.h>
#include <windows.h>
#include <xinput.h>

typedef DWORD(WINAPI *get_state_fn)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *set_state_fn)(DWORD, XINPUT_VIBRATION *);
typedef DWORD(WINAPI *caps_fn)(DWORD, DWORD, XINPUT_CAPABILITIES *);
typedef DWORD(WINAPI *battery_fn)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION *);
typedef DWORD(WINAPI *keystroke_fn)(DWORD, DWORD, XINPUT_KEYSTROKE *);
typedef void(WINAPI *enable_fn)(BOOL);

static keystroke_fn keystroke;

/* the keystrokes waiting, as VK_PAD_ codes (hex) with d or u */
static void keys(const char *label)
{
    char line[256] = "";
    size_t at = 0;
    XINPUT_KEYSTROKE k;
    for (int i = 0; i < 32 && keystroke(XUSER_INDEX_ANY, 0, &k) == ERROR_SUCCESS; i++)
        at += (size_t)snprintf(line + at, sizeof(line) - at, " %x%c%u", k.VirtualKey,
                               k.Flags & XINPUT_KEYSTROKE_KEYDOWN ? 'd' : 'u', k.UserIndex);
    printf("xinput keys %s%s empty %d\n", label, line, keystroke(0, 0, &k) == ERROR_EMPTY);
}

/* the pad's next state after `packet`, waiting up to two seconds for it */
static DWORD next_state(get_state_fn get, DWORD packet, XINPUT_STATE *s)
{
    DWORD r = ERROR_DEVICE_NOT_CONNECTED;
    for (int i = 0; i < 200; i++) {
        r = get(0, s);
        if (r == ERROR_SUCCESS && s->dwPacketNumber != packet)
            break;
        Sleep(10);
    }
    return r;
}

static void show(const char *label, DWORD r, const XINPUT_STATE *s)
{
    const XINPUT_GAMEPAD *g = &s->Gamepad;
    printf("xinput %s %lu buttons %04x triggers %u %u sticks %d %d %d %d\n", label, r, g->wButtons, g->bLeftTrigger,
           g->bRightTrigger, g->sThumbLX, g->sThumbLY, g->sThumbRX, g->sThumbRY);
}

int main(void)
{
    HMODULE xi = LoadLibraryA("xinput1_4.dll");
    get_state_fn get = xi ? (get_state_fn)(void *)GetProcAddress(xi, "XInputGetState") : NULL;
    set_state_fn set = xi ? (set_state_fn)(void *)GetProcAddress(xi, "XInputSetState") : NULL;
    caps_fn caps = xi ? (caps_fn)(void *)GetProcAddress(xi, "XInputGetCapabilities") : NULL;
    battery_fn battery = xi ? (battery_fn)(void *)GetProcAddress(xi, "XInputGetBatteryInformation") : NULL;
    enable_fn enable = xi ? (enable_fn)(void *)GetProcAddress(xi, "XInputEnable") : NULL;
    keystroke = xi ? (keystroke_fn)(void *)GetProcAddress(xi, "XInputGetKeystroke") : NULL;
    if (!get || !set || !caps || !battery || !enable || !keystroke) {
        printf("xinput functions missing\n");
        return 1;
    }

    XINPUT_STATE s = {0};
    DWORD r = next_state(get, 0, &s);
    XINPUT_CAPABILITIES c = {0};
    DWORD cr = caps(0, XINPUT_FLAG_GAMEPAD, &c);
    XINPUT_STATE none;
    printf("xinput caps %lu type %u sub %u buttons %04x vibration %u %u others %lu %lu\n", cr, c.Type, c.SubType,
           c.Gamepad.wButtons, c.Vibration.wLeftMotorSpeed, c.Vibration.wRightMotorSpeed, get(1, &none),
           caps(3, 0, &c));
    show("held", r, &s);
    keys("held");

    XINPUT_BATTERY_INFORMATION b = {0};
    r = battery(0, BATTERY_DEVTYPE_GAMEPAD, &b);
    printf("xinput battery %lu type %u level %u\n", r, b.BatteryType, b.BatteryLevel);

    XINPUT_VIBRATION v = {0x4000, 0xc000};
    DWORD sr = set(0, &v);
    DWORD packet = s.dwPacketNumber;
    r = next_state(get, packet, &s);
    printf("xinput rumble %lu newer %d\n", sr, s.dwPacketNumber != packet);
    show("answer", r, &s);
    keys("answer");

    enable(FALSE);
    XINPUT_STATE off = {0};
    r = get(0, &off);
    printf("xinput disabled %lu buttons %04x same packet %d\n", r, off.Gamepad.wButtons,
           off.dwPacketNumber == s.dwPacketNumber);
    enable(TRUE);
    r = get(0, &off);
    printf("xinput enabled %lu buttons %04x\n", r, off.Gamepad.wButtons);
    v.wLeftMotorSpeed = v.wRightMotorSpeed = 0;
    set(0, &v);
    printf("xinput done\n");
    return 0;
}
