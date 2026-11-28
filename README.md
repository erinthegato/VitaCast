# VitaCast

Stream your PS Vita screen over Wi-Fi. Watch it in a browser or VLC, then mirror that to a Roku/TV.

## Build
Push to GitHub. The **Actions** tab builds `vitacast.suprx` (download it from the run's artifacts).

## Install
1. Copy `vitacast.suprx` to `ur0:tai/`.
2. In `ur0:tai/config.txt`, add it under a game's title ID (or `*ALL` for every game):
   ```
   *PCSE00000
   ur0:tai/vitacast.suprx
   ```
3. Reboot the Vita.

## Use
1. Start the game, wait ~5 seconds.
2. Find the Vita's IP in `ux0:data/vitacast/log.txt` (or Settings → Network).
3. Open `http://<vita-ip>:8080` in a browser or VLC on the same Wi-Fi.

## Tweaks (top of `src/main.c`)
- `TARGET_FPS` — frames per second (default 15)
- `JPEG_RATIO` — higher = smaller/faster, lower quality

## If something's wrong
- **Nothing loads:** check `ux0:data/vitacast/log.txt` for errors.
- **Red and blue colors swapped:** change `SCE_JPEGENC_PIXELFORMAT_ARGB8888` in `capture_frame()`.
- **Game lags:** lower `TARGET_FPS` or raise `JPEG_RATIO`.
