# spotify (disabled)

Spotify now-playing + login by QR code, switched off for now. The component and `components/apps/spotify_app.c` are intact.

To re-enable:
1. `main/main.c`: `#include "spotify.h"` and call `spotify_start();` after `flights_start();`; add `spotify` to `main/CMakeLists.txt` REQUIRES.
2. `components/apps`: add `"spotify_app.c"` to SRCS, `spotify` to REQUIRES, `APP_SPOTIFY` back in `apps_internal.h` and `apps.c` (`launcher_register(&APP_SPOTIFY)`).
3. `components/webui`: paste `webui_handlers.c.txt` before the rotation handlers, add the five URIs
   (`/spotify/login`, `/callback`, `/api/spotify` GET and POST, `/api/spotify/logout`), `#include "spotify.h"`, `spotify` in REQUIRES.
4. `web/index.html`: restore the tab (`['sp','Spotify']`), the section and the script from `panel_tab.html.txt`.
