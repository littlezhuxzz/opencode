import { common } from '@kit.AbilityKit';
import { display, NodeContent, window } from '@kit.ArkUI';
import { fileIo as fs, fileUri, picker } from '@kit.CoreFileKit';
import { pointer } from '@kit.InputKit';
import { FileDialogRequestInfo, NativeBridge } from '../common/NativeBridge';

function mapTouchAction(type: TouchType): number {
  switch (type) {
    case TouchType.Down:
      return 0;
    case TouchType.Up:
      return 1;
    case TouchType.Move:
      return 2;
    case TouchType.Cancel:
      return 3;
    default:
      return -1;
  }
}

function mapMouseButton(btn: MouseButton): number {
  switch (btn) {
    case MouseButton.Left:
      return 1;
    case MouseButton.Right:
      return 2;
    case MouseButton.Middle:
      return 4;
    case MouseButton.Back:
      return 8;
    case MouseButton.Forward:
      return 16;
    default:
      return 0;
  }
}

function mapCursorStyle(code: number): pointer.PointerStyle {
  switch (code) {
    case 1:
      return pointer.PointerStyle.HAND_POINTING;
    case 2:
      return pointer.PointerStyle.TEXT_CURSOR;
    case 3:
      return pointer.PointerStyle.CROSS;
    case 4:
      return pointer.PointerStyle.HAND_OPEN;
    case 5:
      return pointer.PointerStyle.HAND_GRABBING;
    case 6:
      return pointer.PointerStyle.MOVE;
    case 7:
      return pointer.PointerStyle.CURSOR_FORBID;
    case 8:
      return pointer.PointerStyle.WEST_EAST;
    case 9:
      return pointer.PointerStyle.NORTH_SOUTH;
    case 10:
      return pointer.PointerStyle.NORTH_EAST_SOUTH_WEST;
    case 11:
      return pointer.PointerStyle.NORTH_WEST_SOUTH_EAST;
    case 13:
      return pointer.PointerStyle.ZOOM_IN;
    case 14:
      return pointer.PointerStyle.ZOOM_OUT;
    default:
      return pointer.PointerStyle.DEFAULT;
  }
}

@Entry
@Component
struct Index {
  @StorageLink('appForeground') @Watch('onAppForegroundChange') appForeground: boolean = true;
  @StorageLink('statusBarTopVp') @Watch('onTopInsetChange') statusBarTopVp: number = 0;
  @StorageLink('navBarBottomVp') navBarBottomVp: number = 0;
  private rootSlot: NodeContent = new NodeContent();
  private stackGlobalX: number = 0;
  private stackGlobalY: number = 0;
  private lastCursor: number = -1;
  private windowId: number = -1;
  private dialogInFlight: boolean = false;
  private pollTimer: number = -1;
  private lastPinchRatio: number = 0;
  private ctrlDown: boolean = false;
  private shiftDown: boolean = false;
  private altDown: boolean = false;
  private metaDown: boolean = false;

  aboutToAppear(): void {
    try {
      const disp = display.getDefaultDisplaySync();
      if (disp !== undefined && disp !== null && disp.densityPixels > 0) {
        NativeBridge.setDensity(disp.densityPixels);
      }
    } catch (err) {
      console.warn(`[Index] density query failed: ${JSON.stringify(err)}`);
    }
    try {
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      window.getLastWindow(ctx).then((win: window.Window) => {
        this.windowId = win.getWindowProperties().id;
      }).catch((_err: Object) => {
        // Ignore if window ID cannot be queried yet.
      });
    } catch (_err) {
      // Ignore.
    }
    NativeBridge.start();
    if (this.appForeground) {
      NativeBridge.onForeground();
    }
    this.pollTimer = setInterval(() => {
      this.syncDesktopState();
    }, 150);
  }

  aboutToDisappear(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  onAppForegroundChange(): void {
    if (this.appForeground) {
      NativeBridge.onForeground();
    } else {
      NativeBridge.onBackground();
    }
  }

  onTopInsetChange(): void {
    NativeBridge.setSurfaceOrigin(this.stackGlobalX, this.stackGlobalY + this.statusBarTopVp);
  }

  private reportAreaOrigin(area: Area): void {
    const gx = typeof area.globalPosition.x === 'number' ? area.globalPosition.x : 0;
    const gy = typeof area.globalPosition.y === 'number' ? area.globalPosition.y : 0;
    this.stackGlobalX = gx;
    this.stackGlobalY = gy;
    NativeBridge.setSurfaceOrigin(gx, gy + this.statusBarTopVp);
  }

  private syncDesktopState(): void {
    if (!this.appForeground) {
      return;
    }
    const cursor = NativeBridge.getCursor();
    if (cursor !== this.lastCursor && this.windowId >= 0) {
      this.lastCursor = cursor;
      try {
        pointer.setPointerStyleSync(this.windowId, mapCursorStyle(cursor));
      } catch (_err) {
        // Some form factors ignore pointer style changes.
      }
    }
    if (!this.dialogInFlight) {
      const req = NativeBridge.pollFileDialog();
      if (req !== undefined) {
        this.handleFileDialog(req);
      }
    }
  }

  private stageUriToSandbox(uri: string): string | undefined {
    try {
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const inboxDir = `${ctx.filesDir}/inbox`;
      try {
        fs.mkdirSync(inboxDir, true);
      } catch (_err) {
        // Already exists.
      }
      const parsed = new fileUri.FileUri(uri);
      const name = parsed.name.length > 0 ? parsed.name : `file_${Date.now()}`;
      const destPath = `${inboxDir}/${name}`;
      const src = fs.openSync(uri, fs.OpenMode.READ_ONLY);
      try {
        const dst = fs.openSync(destPath, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
        try {
          fs.copyFileSync(src.fd, dst.fd);
        } finally {
          fs.closeSync(dst);
        }
      } finally {
        fs.closeSync(src);
      }
      return destPath;
    } catch (err) {
      console.warn(`[Index] failed to stage picked uri: ${JSON.stringify(err)}`);
      return undefined;
    }
  }

  private handleFileDialog(req: FileDialogRequestInfo): void {
    this.dialogInFlight = true;
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    const docPicker = new picker.DocumentViewPicker(ctx);
    if (req.kind === 1) {
      const opts = new picker.DocumentSaveOptions();
      if (req.fileName.length > 0) {
        opts.newFileNames = [req.fileName];
      }
      docPicker.save(opts).then((uris: Array<string>) => {
        if (uris.length > 0) {
          const parsed = new fileUri.FileUri(uris[0]);
          const path = parsed.path;
          NativeBridge.answerFileDialog(req.id, path.length === 0, path);
        } else {
          NativeBridge.answerFileDialog(req.id, true, '');
        }
      }).catch((err: Object) => {
        console.warn(`[Index] save dialog failed: ${JSON.stringify(err)}`);
        NativeBridge.answerFileDialog(req.id, true, '');
      }).finally(() => {
        this.dialogInFlight = false;
      });
      return;
    }
    const opts = new picker.DocumentSelectOptions();
    opts.maxSelectNumber = req.multiple ? 20 : 1;
    if (req.kind === 2) {
      opts.selectMode = picker.DocumentSelectMode.FOLDER;
    } else if (req.filters.length > 0) {
      const filters: Array<string> = [];
      let totalLen = 0;
      for (const entry of req.filters.split('\n')) {
        if (entry.length === 0) {
          continue;
        }
        if (totalLen + entry.length > 100) {
          break;
        }
        filters.push(entry);
        totalLen += entry.length;
      }
      if (filters.length > 0) {
        opts.fileSuffixFilters = filters;
      }
    }
    docPicker.select(opts).then((uris: Array<string>) => {
      const paths: Array<string> = [];
      for (const uri of uris) {
        if (req.kind === 2) {
          const parsed = new fileUri.FileUri(uri);
          if (parsed.path.length > 0) {
            paths.push(parsed.path);
          }
        } else {
          const staged = this.stageUriToSandbox(uri);
          if (staged !== undefined) {
            paths.push(staged);
          }
        }
      }
      NativeBridge.answerFileDialog(req.id, paths.length === 0, paths.join('\n'));
    }).catch((err: Object) => {
      console.warn(`[Index] open dialog failed: ${JSON.stringify(err)}`);
      NativeBridge.answerFileDialog(req.id, true, '');
    }).finally(() => {
      this.dialogInFlight = false;
    });
  }

  private handleTouch(event: TouchEvent): void {
    if (event.source === SourceType.Mouse) {
      return;
    }
    const action = mapTouchAction(event.type);
    if (action < 0 || event.changedTouches === undefined || event.changedTouches.length === 0) {
      return;
    }
    for (const point of event.changedTouches) {
      NativeBridge.dispatchTouch(action, point.id, point.x, point.y - this.statusBarTopVp);
    }
    if (action === 1) {
      this.syncDesktopState();
    }
  }

  private handleMouse(event: MouseEvent): void {
    let action = -1;
    switch (event.action) {
      case MouseAction.Press:
        action = 0;
        break;
      case MouseAction.Release:
        action = 1;
        break;
      case MouseAction.Move:
        action = 2;
        break;
      default:
        return;
    }
    const btn = mapMouseButton(event.button);
    NativeBridge.dispatchMouse(action, btn, event.x, event.y - this.statusBarTopVp);
    this.syncDesktopState();
  }

  private handleAxis(event: AxisEvent): void {
    let phase = 1;
    if (event.action === AxisAction.BEGIN) {
      phase = 0;
      this.lastPinchRatio = 0;
    } else if (event.action === AxisAction.END || event.action === AxisAction.CANCEL) {
      phase = 2;
    }
    const rawDx = event.getHorizontalAxisValue();
    const rawDy = event.getVerticalAxisValue();
    const step = event.scrollStep ?? 0;
    const dx = step > 0 ? -(rawDx / 15.0) * 20.0 : -rawDx;
    const dy = step > 0 ? -(rawDy / 15.0) * 20.0 : -rawDy;
    const ratio = event.getPinchAxisScaleValue();
    let pinchDelta = 0;
    if (ratio > 0) {
      if (this.lastPinchRatio > 0) {
        pinchDelta = ratio / this.lastPinchRatio - 1.0;
      }
      this.lastPinchRatio = ratio;
    }
    if (phase === 2) {
      this.lastPinchRatio = 0;
    }
    NativeBridge.dispatchAxis(event.x, event.y - this.statusBarTopVp, dx, dy, pinchDelta, phase);
  }

  private updateTrackedModifiers(keyCode: number, down: boolean): void {
    if (keyCode === 2047 || keyCode === 2048) {
      this.shiftDown = down;
    } else if (keyCode === 2072 || keyCode === 2073) {
      this.ctrlDown = down;
    } else if (keyCode === 2045 || keyCode === 2046) {
      this.altDown = down;
    } else if (keyCode === 2076 || keyCode === 2077) {
      this.metaDown = down;
    }
  }

  private handleKey(event: KeyEvent): boolean {
    const down = event.type === KeyType.Down;
    const up = event.type === KeyType.Up;
    if (!down && !up) {
      return false;
    }
    this.updateTrackedModifiers(event.keyCode, down);
    let shift = this.shiftDown;
    let ctrl = this.ctrlDown;
    let alt = this.altDown;
    let meta = this.metaDown;
    if (event.getModifierKeyState !== undefined) {
      try {
        shift = shift || event.getModifierKeyState(['Shift']);
        ctrl = ctrl || event.getModifierKeyState(['Ctrl']);
        alt = alt || event.getModifierKeyState(['Alt']);
        meta = meta || event.getModifierKeyState(['Fn']);
      } catch (_err) {
        // Fall back to manually tracked modifier keys.
      }
    }
    const mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0) | (meta ? 8 : 0);
    // Keep system/volume/back keys unhandled so OS navigation still works.
    if (event.keyCode === 16 || event.keyCode === 17 || event.keyCode === 18 || event.keyCode === 22) {
      return false;
    }
    const text = event.unicode !== undefined && event.unicode > 0 ? String.fromCodePoint(event.unicode) : '';
    NativeBridge.dispatchKey(down ? 0 : 1, event.keyCode, mods, text);
    this.syncDesktopState();
    return true;
  }

  build() {
    Stack() {
      ContentSlot(this.rootSlot)
    }
    .width('100%')
    .height('100%')
    .padding({ top: this.statusBarTopVp, bottom: this.navBarBottomVp })
    .backgroundColor($r('app.color.start_window_background'))
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
    .focusable(true)
    .defaultFocus(true)
    .onAreaChange((_oldArea: Area, newArea: Area) => {
      this.reportAreaOrigin(newArea);
    })
    .onAttach(() => {
      NativeBridge.setSurfaceOrigin(this.stackGlobalX, this.stackGlobalY + this.statusBarTopVp);
      NativeBridge.bindSurface(this.rootSlot);
    })
    .onDetach(() => {
      NativeBridge.unbindSurface();
    })
    .onTouch((event: TouchEvent) => {
      this.handleTouch(event);
    })
    .onMouse((event: MouseEvent) => {
      this.handleMouse(event);
    })
    .onHover((isHover: boolean) => {
      if (!isHover) {
        NativeBridge.dispatchMouse(3, 0, 0, 0);
      }
    })
    .onAxisEvent((event: AxisEvent) => {
      this.handleAxis(event);
    })
    .onKeyEvent((event: KeyEvent) => {
      return this.handleKey(event);
    })
  }
}
