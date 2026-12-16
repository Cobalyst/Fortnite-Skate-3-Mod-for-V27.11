#pragma once

// The game window's raw-input controller messages (profiler: with the Bluetooth pad in
// use, the game thread's message pump (PeekMessageW) and other window calls slowed down and skate
// mode fell to 12 fps; with the pad idle it ran at 60-70). Fortnite and the skate engine read the
// Xbox pad through XInput, so while skating the window's registrations for joystick / gamepad /
// multi-axis HID raw input are removed, and put back exactly as they were when skating ends.
// Also counts the messages the game thread takes off its queue, logged once a minute as "[messages]".
namespace RawInputGuard
{
    void Install();       // game thread, once: the message counter
    void InstallFilter(); // at load, after MH_Initialize: Fortnite's controller raw-input requests are left out
    void BeginSkating();  // game thread
    void EndSkating();    // game thread
    // Game thread, every frame: while skating, takes out controller registrations made again; in the
    // server process, keeps them out for good.
    void Tick(bool bServer);

    // Skate controls only (the = key while skating): key presses never reach Fortnite, except Esc and
    // Alt+F4. The skate controls read the keys directly, so they keep working. Called every frame; if the
    // mod stops calling it, the keyboard is Fortnite's again after a second. The mouse is not affected.
    void KeepKeyboard(bool bOn);

    // Was this key, which is down now, pressed into an overlay in front of the game (ATLAS's console or menu)? Then it
    // is text and not a control.
    bool Typed(int VirtualKey);
}
