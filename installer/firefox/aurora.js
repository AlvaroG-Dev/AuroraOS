// Valores por omision de Firefox en AuroraOS (browser/defaults/preferences).
// Sin GPU de Linux en todos los equipos: dibujo por software (WebRender software,
// sin GL ni VA-API ni dmabuf), estable en QEMU y en el hardware real.
pref("gfx.webrender.software", true);
pref("layers.acceleration.disabled", true);
pref("gfx.webrender.compositor", false);
pref("widget.dmabuf.force-enabled", false);
pref("media.hardware-video-decoding.enabled", false);
pref("media.ffmpeg.vaapi.enabled", false);
pref("media.rdd-process.enabled", false);
// Sin aislamiento del sistema (ver /usr/bin/firefox): que Firefox no lo intente.
pref("security.sandbox.content.level", 0);
pref("dom.ipc.processCount", 2);
// Sin servicios de segundo plano que no tienen sentido en un sistema recien instalado.
pref("browser.shell.checkDefaultBrowser", false);
pref("app.update.auto", false);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("toolkit.telemetry.enabled", false);
pref("extensions.pocket.enabled", false);
pref("browser.aboutwelcome.enabled", false);
pref("general.useragent.locale", "es-ES");
pref("intl.locale.requested", "es-ES,en-US");
