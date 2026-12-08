#pragma once

// Ifrit charge visualizer: a bar in the middle of the screen while an Ifrit attack is being
// charged, showing the charge frames, the move's max-charge window and the damage the game would
// give on release; after the release, what the game actually gave.
//
// What the game does (dmc1.exe, found in its Ifrit move code):
//   player +0x1E50  charge frames: +1 every frame the attack button is held during the charge
//   player +0xE4B   bit 0x40 = "fully charged" window, switched on and off by the move's animation
//   player +0x1E54  on release: 1 if that bit was on at the release frame, else 0
//   player +0x19A0  attack power: the game raises it on release. In the window it gets the fixed
//                   max bonus; outside it, a bonus that grows with the charge frames.
//   player +0x0 / +0x1 / +0x2  state: [1] = move (0x25 Meteor, 0x3D / 0x36 ... see .cpp),
//                   [2] = step of the move (goes up by one on release)
namespace ifrit_charge {
void Update(bool focused);  // every frame (render thread), whether or not the overlay is shown;
                            // the toggle key turns the bar on / off (on = the mission is practice)
bool On();
void Draw();    // between NewFrame and Render
}  // namespace ifrit_charge
