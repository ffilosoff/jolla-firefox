// Sailfish: no usable desktop GL (GPU only via libhybris) -> software rendering
user_pref("gfx.webrender.software", true);
user_pref("layers.acceleration.disabled", true);
user_pref("widget.dmabuf.force-enabled", false);
user_pref("media.hardware-video-decoding.enabled", false);
// dense phone screen
user_pref("layout.css.devPixelsPerPx", "2.0");
// quiet first run
user_pref("browser.shell.checkDefaultBrowser", false);
user_pref("browser.aboutwelcome.enabled", false);
user_pref("datareporting.policy.dataSubmissionEnabled", false);
user_pref("toolkit.telemetry.reportingpolicy.firstRun", false);
user_pref("app.update.auto", false);
// touch: don't guess, always handle touch events (GTK delivers them, see ~/opt/logs)
user_pref("dom.w3c_touch_events.enabled", 1);
user_pref("apz.allow_zooming", true);
// skip the first-run Terms-of-Use / welcome modal
user_pref("termsofuse.bypassNotification", true);
user_pref("browser.preonboarding.enabled", false);
user_pref("browser.startup.homepage_override.mstone", "ignore");
