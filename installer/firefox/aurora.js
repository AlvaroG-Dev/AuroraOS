// Valores por omision de Firefox en AuroraOS (browser/defaults/preferences).
// Dibujo por software (WebRender software, sin GL ni VA-API ni dmabuf): es lo que se usa
// en QEMU y sin iGPU de Intel. Con iGPU, aurora.cfg cambia estos valores.
pref("gfx.webrender.software", true);
pref("layers.acceleration.disabled", true);
pref("gfx.webrender.compositor", false);
// Menus con esquinas transparentes; las de la ventana las pone Aurora.
pref("widget.transparent-windows", true);
pref("widget.gtk.rounded-bottom-corners.enabled", false);
pref("widget.dmabuf.force-enabled", false);
pref("media.hardware-video-decoding.enabled", false);
pref("media.ffmpeg.vaapi.enabled", false);
// Sin aislamiento del sistema (ver /usr/bin/firefox): que Firefox no lo intente.
pref("security.sandbox.content.level", 0);
// El proceso de red (socket) no se desactiva con MOZ_DISABLE_*: en Firefox 162 solo
// con esta pref. Con el sandbox puesto moria en bucle en Aurora (senal 64 y luego
// "exited with status 1") y YouTube decia que no podia reproducir.
pref("security.sandbox.socket.process.level", 0);
pref("dom.ipc.processCount", 2);
// Sin servicios de segundo plano que no tienen sentido en un sistema recien instalado.
pref("browser.shell.checkDefaultBrowser", false);
// Abrir y guardar con el selector de Aurora (xdg-desktop-portal).
pref("widget.use-xdg-desktop-portal.file-picker", 1);
pref("app.update.auto", false);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("toolkit.telemetry.enabled", false);
pref("extensions.pocket.enabled", false);
pref("browser.aboutwelcome.enabled", false);
pref("general.useragent.locale", "es-ES");
pref("intl.locale.requested", "es-ES,en-US");
// Arranque mas rapido: sin esqueleto de ventana ni restauracion pesada de sesion,
// sin comprobaciones de red en segundo plano durante los primeros segundos.
pref("browser.startup.preXulSkeletonUI", false);
pref("browser.sessionstore.restore_on_demand", true);
pref("browser.sessionstore.restore_tabs_lazily", true);
pref("browser.safebrowsing.malware.enabled", false);
pref("browser.safebrowsing.phishing.enabled", false);
pref("browser.safebrowsing.downloads.enabled", false);
pref("app.normandy.enabled", false);
pref("extensions.update.enabled", false);
pref("browser.newtabpage.activity-stream.feeds.telemetry", false);
pref("browser.newtabpage.activity-stream.telemetry", false);
pref("browser.newtabpage.activity-stream.feeds.section.topstories", false);
pref("browser.newtabpage.activity-stream.showSponsored", false);
pref("browser.newtabpage.activity-stream.showSponsoredTopSites", false);
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);
pref("browser.search.update", false);
// --- Velocidad y memoria (2026-12-21) ---
// La red de AuroraOS es solo IPv4: sin esto cada conexion espera primero al AAAA / IPv6.
pref("network.dns.disableIPv6", true);
pref("network.trr.mode", 5);
// Aislamiento por sitio (Fission): un proceso por web; sin sandbox no aporta y
// multiplica la RAM. Con 2 procesos de contenido basta.
pref("fission.autostart", false);
pref("dom.ipc.processCount.webIsolated", 1);
pref("browser.tabs.unloadOnLowMemory", true);
pref("browser.cache.memory.capacity", 131072);
pref("browser.sessionhistory.max_total_viewers", 2);
// Video por software: AV1 cuesta mucha mas CPU que VP9/H.264 (YouTube elige el
// formato segun lo que anuncia el navegador).
pref("media.av1.enabled", false);
pref("media.ffvpx.enabled", true);
// Menos trabajo de dibujo: sin animaciones decorativas ni lienzo acelerado (no hay GPU).
pref("ui.prefersReducedMotion", 1);
pref("gfx.canvas.accelerated", false);
pref("browser.ml.enable", false);
pref("browser.ml.chat.enabled", false);
pref("extensions.screenshots.disabled", true);
pref("browser.discovery.enabled", false);
pref("browser.urlbar.quicksuggest.enabled", false);
// --- Menos lag (2026-12-26): sin animaciones ni efectos caros con dibujo por software ---
pref("general.smoothScroll", false);
pref("general.smoothScroll.mouseWheel", false);
pref("apz.overscroll.enabled", false);
pref("toolkit.cosmeticAnimations.enabled", false);
pref("browser.tabs.animate", false);
pref("browser.fullscreen.animate", false);
pref("browser.download.animateNotifications", false);
// backdrop-filter (desenfoque) es muy caro sin GPU.
pref("layout.css.backdrop-filter.enabled", false);
// Sin proceso de GPU aparte (no hay GPU que aislar): una IPC menos por fotograma.
pref("layers.gpu-process.enabled", false);
// Menos escrituras a disco en segundo plano (el disco/USB de Aurora es lento y
// fsync bloquea): sesion cada minuto en vez de cada 15 s, sin precarga de conexiones.
pref("browser.sessionstore.interval", 60000);
pref("browser.places.speculativeConnect.enabled", false);
pref("network.http.speculative-parallel-limit", 0);
pref("network.prefetch-next", false);
pref("network.dns.disablePrefetch", true);
pref("browser.cache.disk.smart_size.enabled", false);
pref("browser.cache.disk.capacity", 262144);
pref("browser.urlbar.suggest.searches", false);
pref("browser.search.suggest.enabled", false);
pref("browser.contentblocking.report.lockwise.enabled", false);
// --- Menos trabajo en segundo plano (2026-12-27) ---
// Los procesos "Privileged Content" y "WebExtensions" eran el 2o y 4o con mas CPU en el
// Portege con una pagina local: nueva pestana precargada, extensiones de sistema y
// servicios de busqueda/traduccion que no hacen falta para navegar.
pref("browser.newtab.preload", false);
pref("browser.newtabpage.activity-stream.feeds.topsites", false);
pref("browser.newtabpage.activity-stream.feeds.snippets", false);
pref("browser.newtabpage.activity-stream.feeds.section.highlights", false);
pref("browser.newtabpage.activity-stream.feeds.recommendationprovider", false);
pref("browser.translations.enable", false);
pref("browser.translations.automaticallyPopup", false);
pref("extensions.formautofill.available", "off");
pref("extensions.formautofill.creditCards.available", false);
pref("browser.topsites.contile.enabled", false);
pref("browser.region.update.enabled", false);
pref("browser.urlbar.suggest.topsites", false);
pref("browser.contentblocking.database.enabled", false);
pref("dom.ipc.processPrelaunch.enabled", false);
pref("dom.ipc.keepProcessesAlive.web", 0);
pref("browser.sessionstore.max_tabs_undo", 3);
pref("places.history.expiration.max_pages", 20000);
pref("toolkit.telemetry.unified", false);
pref("toolkit.telemetry.archive.enabled", false);
pref("browser.pagethumbnails.capturing_disabled", true);
pref("browser.bookmarks.max_backups", 1);
