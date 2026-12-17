# v0.3.1
- Fixed: clicks were almost never corrected. Jumps now count as safe once they land, and touching triggers or coins no longer stops the prediction.
- Fixed: with noclip, the hidden prediction player's deaths were counted as yours, which could kill you.
- The prediction player copies more of your state (button, jump buffer, slopes), so predictions match better.
- The prediction player's effects are never shown in the level.

# v0.3.0
- Added "60 Tick Correction" setting
- Delayed holds keep their length instead of collapsing into one-frame taps
- Simulation budget scales with leeway and look-ahead, so more delays get checked
- Fixed stale button state in the simulation and leftover state between levels
