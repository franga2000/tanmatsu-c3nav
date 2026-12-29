# c3nav

A port of the [c3nav](https://github.com/c3nav/c3nav/) to the [Tanmatsu](https://nicolaielectronics.nl/tanmatsu/) platform.

## Usage

- arrow keys to move
- +/- to zoom
- key corresponding to the floor/level to move between floors/levels
- L to locate using Wi-Fi signal (if supported on your device)
- H to go back to the initial view
- R to reload the visible tiles from the server 
 
## Compatibility

Tested with the [WHY2025 badge](https://wiki.why2025.org/Badge) based on [the Tanmatsu port by sebastius](https://github.com/sebastius/why2025-tanmatsu). CI builds are done for Tanmatsu as well, but I don't have one to test with.

Wi-Fi location on the WHY2025 badge relies on a modified `esp-hosted` firmware (TODO: publish the C6 firmware).
