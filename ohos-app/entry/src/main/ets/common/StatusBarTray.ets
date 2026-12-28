import { common, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { preferences } from '@kit.ArkData';
import { BusinessError, emitter } from '@kit.BasicServicesKit';
import { statusBarManager } from '@kit.DeskTopExtensionKit';
import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN: number = 0x5200;
const TAG: string = 'OpenCodeTray';
const PREF_NAME: string = 'opencode_tray_prefs';
const KEY_CLOSE_TO_TRAY: string = 'close_to_tray';

const MENU_SHOW: string = 'show';
const MENU_HIDE: string = 'hide';
const MENU_CLOSE_TO_TRAY: string = 'toggle_close_to_tray';

export class StatusBarTray {
  private context: common.UIAbilityContext;
  private win: window.Window | undefined = undefined;
  private registered: boolean = false;
  private windowActive: boolean = true;
  private closeToTray: boolean = false;
  private whitePixelMap: image.PixelMap | undefined = undefined;
  private blackPixelMap: image.PixelMap | undefined = undefined;
  private prefs: preferences.Preferences | undefined = undefined;

  private readonly onIconClick = (eventData: emitter.EventData): void => {
    const data = eventData.data;
    if (data !== undefined && data['iconClickType'] === 'leftClick') {
      this.toggleWindow();
    }
  };

  private readonly onMenuClick = (eventData: emitter.EventData): void => {
    const data = eventData.data;
    if (data === undefined) {
      return;
    }
    const menuCode = data['menuCode'] as string;
    hilog.info(DOMAIN, TAG, 'rightMenuClick: %{public}s', menuCode);
    switch (menuCode) {
      case MENU_SHOW:
        this.showOrFocus();
        break;
      case MENU_HIDE:
        this.minimizeWindow();
        break;
      case MENU_CLOSE_TO_TRAY:
        this.toggleCloseToTray();
        break;
      default:
        break;
    }
  };

  constructor(context: common.UIAbilityContext) {
    this.context = context;
  }

  setWindow(win: window.Window | undefined): void {
    this.win = win;
  }

  setWindowActive(active: boolean): void {
    this.windowActive = active;
  }

  async init(win: window.Window): Promise<void> {
    this.win = win;
    await this.loadPrefs();

    let supported = false;
    try {
      supported = await statusBarManager.isStatusBarCapabilitySupported(this.context);
    } catch (err) {
      const be = err as BusinessError;
      hilog.warn(DOMAIN, TAG, 'isStatusBarCapabilitySupported failed: %{public}d %{public}s',
        be.code ?? -1, be.message ?? JSON.stringify(err));
      return;
    }
    hilog.info(DOMAIN, TAG, 'status bar capability supported=%{public}s', String(supported));
    if (!supported) {
      return;
    }

    try {
      await this.loadIcons();
      if (this.whitePixelMap === undefined || this.blackPixelMap === undefined) {
        hilog.warn(DOMAIN, TAG, 'tray icons missing, skipping registration');
        return;
      }

      const item: statusBarManager.StatusBarItem = {
        icons: {
          white: this.whitePixelMap,
          black: this.blackPixelMap,
        },
        quickOperation: {
          title: 'OpenCode',
          height: 1,
          abilityName: '',
        },
        statusBarGroupMenu: this.buildGroupMenus(),
        hoverTips: 'OpenCode',
      };

      statusBarManager.addToStatusBar(this.context, item);
      statusBarManager.on('statusBarIconClick', this.onIconClick);
      statusBarManager.on('rightMenuClick', this.onMenuClick);
      this.registered = true;
      hilog.info(DOMAIN, TAG, 'registered status bar tray icon (closeToTray=%{public}s)',
        String(this.closeToTray));
    } catch (err) {
      const be = err as BusinessError;
      hilog.warn(DOMAIN, TAG, 'addToStatusBar failed: %{public}d %{public}s',
        be.code ?? -1, be.message ?? JSON.stringify(err));
      this.releaseIcons();
    }
  }

  async handleWindowWillClose(): Promise<boolean> {
    if (this.registered && this.closeToTray) {
      hilog.info(DOMAIN, TAG, 'intercepting close -> minimize to tray');
      this.minimizeWindow();
      return true;
    }
    return false;
  }

  destroy(): void {
    if (this.registered) {
      try {
        statusBarManager.off('statusBarIconClick', this.onIconClick);
      } catch (_err) {
        // Ignore teardown errors.
      }
      try {
        statusBarManager.off('rightMenuClick', this.onMenuClick);
      } catch (_err) {
        // Ignore teardown errors.
      }
      try {
        statusBarManager.removeFromStatusBar(this.context);
      } catch (err) {
        const be = err as BusinessError;
        // 1010710004: cannot delete when no window is in foreground (process already exiting).
        hilog.info(DOMAIN, TAG, 'removeFromStatusBar skipped/failed: %{public}d %{public}s',
          be.code ?? -1, be.message ?? '');
      }
      this.registered = false;
    }
    this.releaseIcons();
    this.win = undefined;
  }

  private buildGroupMenus(): statusBarManager.StatusBarGroupMenu[] {
    const showItem: statusBarManager.StatusBarMenuItem = {
      title: '显示 OpenCode',
      menuCode: MENU_SHOW,
      menuAction: {
        abilityName: 'EntryAbility',
        moduleName: 'entry',
        notifyOnly: true,
      },
    };
    const hideItem: statusBarManager.StatusBarMenuItem = {
      title: '隐藏窗口',
      menuCode: MENU_HIDE,
      menuAction: {
        abilityName: 'EntryAbility',
        moduleName: 'entry',
        notifyOnly: true,
      },
    };
    const closeToggleItem: statusBarManager.StatusBarMenuItem = {
      title: '关闭时最小化到托盘',
      menuCode: MENU_CLOSE_TO_TRAY,
      menuAction: {
        abilityName: 'EntryAbility',
        moduleName: 'entry',
        notifyOnly: true,
      },
      options: {
        selected: this.closeToTray,
      },
    };
    const group: statusBarManager.StatusBarGroupMenu = [showItem, hideItem, closeToggleItem];
    return [group];
  }

  private toggleWindow(): void {
    const win = this.win;
    if (win === undefined) {
      this.activateAbility();
      return;
    }
    try {
      const status = win.getWindowStatus();
      if (status === window.WindowStatusType.MINIMIZE || !this.windowActive) {
        this.showOrFocus();
      } else {
        this.minimizeWindow();
      }
    } catch (_err) {
      this.showOrFocus();
    }
  }

  private showOrFocus(): void {
    const win = this.win;
    if (win !== undefined) {
      try {
        const status = win.getWindowStatus();
        if (status === window.WindowStatusType.MINIMIZE) {
          win.restore().catch((err: BusinessError) => {
            hilog.warn(DOMAIN, TAG, 'restore failed: %{public}d %{public}s', err.code ?? -1, err.message ?? '');
          });
        }
      } catch (_err) {
        // Proceed with showWindow / startAbility.
      }
      win.showWindow().catch((err: BusinessError) => {
        hilog.warn(DOMAIN, TAG, 'showWindow failed: %{public}d %{public}s', err.code ?? -1, err.message ?? '');
      });
    }
    this.activateAbility();
  }

  private activateAbility(): void {
    const want: Want = {
      bundleName: this.context.abilityInfo.bundleName,
      moduleName: this.context.abilityInfo.moduleName,
      abilityName: this.context.abilityInfo.name,
    };
    this.context.startAbility(want).catch((err: BusinessError) => {
      hilog.warn(DOMAIN, TAG, 'startAbility failed: %{public}d %{public}s', err.code ?? -1, err.message ?? '');
    });
  }

  private minimizeWindow(): void {
    const win = this.win;
    if (win === undefined) {
      return;
    }
    win.minimize().catch((err: BusinessError) => {
      hilog.warn(DOMAIN, TAG, 'minimize failed: %{public}d %{public}s', err.code ?? -1, err.message ?? '');
    });
  }

  private async toggleCloseToTray(): Promise<void> {
    this.closeToTray = !this.closeToTray;
    await this.savePrefs();
    if (!this.registered) {
      return;
    }
    const updated: statusBarManager.StatusBarMenuItem = {
      title: '关闭时最小化到托盘',
      menuCode: MENU_CLOSE_TO_TRAY,
      menuAction: {
        abilityName: 'EntryAbility',
        moduleName: 'entry',
        notifyOnly: true,
      },
      options: {
        selected: this.closeToTray,
      },
    };
    try {
      await statusBarManager.updateStatusBarMenuItem(this.context, updated);
    } catch (err) {
      const be = err as BusinessError;
      hilog.warn(DOMAIN, TAG, 'updateStatusBarMenuItem failed (%{public}d), falling back to full menu update',
        be.code ?? -1);
      try {
        statusBarManager.updateStatusBarMenu(this.context, this.buildGroupMenus());
      } catch (err2) {
        const be2 = err2 as BusinessError;
        hilog.warn(DOMAIN, TAG, 'updateStatusBarMenu fallback failed: %{public}d %{public}s',
          be2.code ?? -1, be2.message ?? '');
      }
    }
  }

  private async loadIcons(): Promise<void> {
    const mgr = this.context.resourceManager;
    const whiteData = await mgr.getRawFileContent('tray_white.png');
    const blackData = await mgr.getRawFileContent('tray_black.png');
    const whiteBuf = whiteData.buffer.slice(whiteData.byteOffset, whiteData.byteOffset + whiteData.byteLength);
    const blackBuf = blackData.buffer.slice(blackData.byteOffset, blackData.byteOffset + blackData.byteLength);
    const whiteSrc = image.createImageSource(whiteBuf);
    const blackSrc = image.createImageSource(blackBuf);
    try {
      this.whitePixelMap = await whiteSrc.createPixelMap();
      this.blackPixelMap = await blackSrc.createPixelMap();
    } finally {
      whiteSrc.release().catch(() => {});
      blackSrc.release().catch(() => {});
    }
  }

  private releaseIcons(): void {
    if (this.whitePixelMap !== undefined) {
      this.whitePixelMap.release().catch(() => {});
      this.whitePixelMap = undefined;
    }
    if (this.blackPixelMap !== undefined) {
      this.blackPixelMap.release().catch(() => {});
      this.blackPixelMap = undefined;
    }
  }

  private async loadPrefs(): Promise<void> {
    try {
      this.prefs = await preferences.getPreferences(this.context, PREF_NAME);
      const val = await this.prefs.get(KEY_CLOSE_TO_TRAY, false);
      this.closeToTray = val === true;
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'loadPrefs failed: %{public}s', JSON.stringify(err));
    }
  }

  private async savePrefs(): Promise<void> {
    if (this.prefs === undefined) {
      return;
    }
    try {
      await this.prefs.put(KEY_CLOSE_TO_TRAY, this.closeToTray);
      await this.prefs.flush();
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'savePrefs failed: %{public}s', JSON.stringify(err));
    }
  }
}
