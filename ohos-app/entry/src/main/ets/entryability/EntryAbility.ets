import { AbilityConstant, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, window } from '@kit.ArkUI';
import { fileIo as fs, fileUri } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { NativeBridge } from '../common/NativeBridge';
import { StatusBarTray } from '../common/StatusBarTray';

const DOMAIN: number = 0x5200;
const TAG: string = 'OpenCodeEntryAbility';
export const KEY_APP_FOREGROUND: string = 'appForeground';

export default class EntryAbility extends UIAbility {
  private windowClass: window.Window | undefined = undefined;
  private tray: StatusBarTray | undefined = undefined;

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    AppStorage.setOrCreate(KEY_APP_FOREGROUND, true);
    this.tray = new StatusBarTray(this.context);
    // Sandbox dirs must be registered before `start()` builds the App / Prefs / LayerHost.
    NativeBridge.setAppDirs(
      this.context.preferencesDir,
      this.context.filesDir,
      this.context.cacheDir,
    );
    NativeBridge.setDarkMode(this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK);
    NativeBridge.setDensity(this.readDensity());
    NativeBridge.start();
    this.installOpenUrlHandler();
    this.handleWant(want);
    hilog.info(DOMAIN, TAG, 'onCreate');
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    this.handleWant(want);
    hilog.info(DOMAIN, TAG, 'onNewWant');
  }

  private copyUriToInbox(uri: string): string | undefined {
    try {
      const inboxDir = `${this.context.filesDir}/inbox`;
      try {
        fs.mkdirSync(inboxDir, true);
      } catch (_err) {
        // Already exists.
      }
      const parsed = new fileUri.FileUri(uri);
      const baseName = parsed.name.length > 0 ? parsed.name : `file_${Date.now()}`;
      const destPath = `${inboxDir}/${baseName}`;
      const src = fs.openSync(uri, fs.OpenMode.READ_ONLY);
      try {
        fs.copyFileSync(src.fd, destPath);
      } finally {
        fs.closeSync(src);
      }
      return destPath;
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'Failed to stage want uri %{public}s: %{public}s', uri, JSON.stringify(err));
      return undefined;
    }
  }

  private handleWant(want: Want): void {
    if (want.uri !== undefined && want.uri.length > 0) {
      const staged = this.copyUriToInbox(want.uri);
      if (staged !== undefined) {
        NativeBridge.openFile(staged);
      }
    }
  }

  private installOpenUrlHandler(): void {
    NativeBridge.setOpenUrlHandler((url: string): boolean => {
      if (url.length === 0) {
        return false;
      }
      try {
        this.context.openLink(url).catch((err: Object) => {
          hilog.warn(DOMAIN, TAG, 'openLink rejected: %{public}s', JSON.stringify(err));
        });
        hilog.info(DOMAIN, TAG, 'openLink dispatched');
        return true;
      } catch (err) {
        hilog.warn(DOMAIN, TAG, 'openLink failed: %{public}s', JSON.stringify(err));
        return false;
      }
    });
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, TAG, `loadContent failed: ${JSON.stringify(err)}`);
        return;
      }
      if (this.windowClass !== undefined) {
        this.applyWindowChrome(this.windowClass);
      }
      hilog.info(DOMAIN, TAG, 'loaded pages/Index');
    });

    try {
      windowStage.getMainWindow().then((win: window.Window) => {
        this.windowClass = win;
        this.applyWindowChrome(win);
        win.on('avoidAreaChange', () => {
          this.updateAvoidArea(win);
        });
        win.on('windowEvent', (ev: window.WindowEventType) => {
          if (ev === window.WindowEventType.WINDOW_ACTIVE) {
            this.tray?.setWindowActive(true);
            NativeBridge.setFocus(true);
          } else if (ev === window.WindowEventType.WINDOW_INACTIVE) {
            this.tray?.setWindowActive(false);
            NativeBridge.setFocus(false);
          } else if (ev === window.WindowEventType.WINDOW_HIDDEN) {
            this.tray?.setWindowActive(false);
          } else if (ev === window.WindowEventType.WINDOW_SHOWN) {
            this.tray?.setWindowActive(true);
          }
        });
        try {
          win.on('windowWillClose', async (): Promise<boolean> => {
            if (this.tray !== undefined) {
              return await this.tray.handleWindowWillClose();
            }
            return false;
          });
        } catch (closeErr) {
          hilog.warn(DOMAIN, TAG, `windowWillClose unsupported: ${JSON.stringify(closeErr)}`);
        }
        this.tray?.init(win);
      }).catch((err: Object) => {
        hilog.warn(DOMAIN, TAG, `getMainWindow failed: ${JSON.stringify(err)}`);
      });
    } catch (err) {
      hilog.warn(DOMAIN, TAG, `window helper failed: ${JSON.stringify(err)}`);
    }
  }

  private applyWindowChrome(win: window.Window): void {
    const isDark = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    win.setWindowLayoutFullScreen(true).then(() => {
      win.setSpecificSystemBarEnabled('status', false).catch((err: Object) => {
        hilog.warn(DOMAIN, TAG, `hide status bar failed: ${JSON.stringify(err)}`);
      });
      win.setSpecificSystemBarEnabled('navigationIndicator', false).catch((err: Object) => {
        hilog.warn(DOMAIN, TAG, `hide nav indicator failed: ${JSON.stringify(err)}`);
      });
      win.setSpecificSystemBarEnabled('navigation', false).catch((err: Object) => {
        hilog.warn(DOMAIN, TAG, `hide navigation bar failed: ${JSON.stringify(err)}`);
      });
      this.updateAvoidArea(win);
    }).catch((err: Object) => {
      hilog.warn(DOMAIN, TAG, `setWindowLayoutFullScreen failed: ${JSON.stringify(err)}`);
    });
    try {
      win.setWindowBackgroundColor(isDark ? '#121314' : '#F0F1F4');
    } catch (err) {
      hilog.warn(DOMAIN, TAG, `setWindowBackgroundColor failed: ${JSON.stringify(err)}`);
    }
    NativeBridge.setDensity(this.readDensity());
    this.updateAvoidArea(win);
  }

  onForeground(): void {
    AppStorage.setOrCreate(KEY_APP_FOREGROUND, true);
    NativeBridge.setDarkMode(this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK);
    NativeBridge.onForeground();
    hilog.info(DOMAIN, TAG, 'onForeground');
  }

  onConfigurationUpdate(newConfig: Configuration): void {
    const isDark = newConfig.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    NativeBridge.setDarkMode(isDark);
    if (this.windowClass !== undefined) {
      try {
        this.windowClass.setWindowBackgroundColor(isDark ? '#121314' : '#F0F1F4');
      } catch (err) {
        hilog.warn(DOMAIN, TAG, `setWindowBackgroundColor on config update failed: ${JSON.stringify(err)}`);
      }
    }
  }

  onBackground(): void {
    AppStorage.setOrCreate(KEY_APP_FOREGROUND, false);
    NativeBridge.onBackground();
    hilog.info(DOMAIN, TAG, 'onBackground');
  }

  onWindowStageDestroy(): void {
    if (this.windowClass !== undefined) {
      try {
        this.windowClass.off('avoidAreaChange');
        this.windowClass.off('windowEvent');
        this.windowClass.off('windowWillClose');
      } catch (err) {
        hilog.warn(DOMAIN, TAG, `off window listeners failed: ${JSON.stringify(err)}`);
      }
      this.windowClass = undefined;
    }
    this.tray?.setWindow(undefined);
  }

  onDestroy(): void {
    this.tray?.destroy();
    this.tray = undefined;
    NativeBridge.shutdown();
    hilog.info(DOMAIN, TAG, 'onDestroy');
  }

  private readDensity(): number {
    try {
      const disp = display.getDefaultDisplaySync();
      if (disp !== undefined && disp !== null && disp.densityPixels > 0) {
        return disp.densityPixels;
      }
    } catch (err) {
      hilog.warn(DOMAIN, TAG, `readDensity failed: ${JSON.stringify(err)}`);
    }
    return 1.0;
  }

  private updateAvoidArea(win: window.Window): void {
    try {
      const density = this.readDensity();
      const area = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const topVp = Math.ceil(area.topRect.height / density);
      const sysBottomVp = Math.ceil(area.bottomRect.height / density);
      let navBottomVp = sysBottomVp;
      try {
        const navArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
        if (navArea.visible) {
          navBottomVp = Math.max(navBottomVp, Math.ceil(navArea.bottomRect.height / density));
        }
      } catch (navErr) {
        hilog.warn(DOMAIN, TAG, `nav avoid area unavailable: ${JSON.stringify(navErr)}`);
      }
      AppStorage.setOrCreate('statusBarTopVp', topVp);
      AppStorage.setOrCreate('navBarBottomVp', navBottomVp);

      let keyboardVp = 0;
      const kbArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_KEYBOARD);
      if (kbArea.visible && kbArea.bottomRect.height > 0) {
        keyboardVp = Math.ceil(kbArea.bottomRect.height / density);
      }
      NativeBridge.setKeyboardInset(keyboardVp);
    } catch (err) {
      hilog.warn(DOMAIN, TAG, `updateAvoidArea failed: ${JSON.stringify(err)}`);
    }
  }
}
