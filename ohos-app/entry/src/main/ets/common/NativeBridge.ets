import runeNapi, { FileDialogRequestInfo } from 'libentry.so';

export { FileDialogRequestInfo };

export class NativeBridge {
  private static available: boolean | undefined = undefined;

  private static isReady(): boolean {
    if (NativeBridge.available === undefined) {
      NativeBridge.available = runeNapi !== null && runeNapi !== undefined;
    }
    return NativeBridge.available;
  }

  static start(): number {
    if (!NativeBridge.isReady()) {
      return -1;
    }
    try {
      return runeNapi.start();
    } catch (err) {
      console.error(`[NativeBridge] start failed: ${JSON.stringify(err)}`);
      return -2;
    }
  }

  static setDensity(density: number): void {
    if (!NativeBridge.isReady() || !(density > 0)) {
      return;
    }
    try {
      runeNapi.setDensity(density);
    } catch (err) {
      console.error(`[NativeBridge] setDensity failed: ${JSON.stringify(err)}`);
    }
  }

  static onBackground(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.onBackground();
    } catch (err) {
      console.error(`[NativeBridge] onBackground failed: ${JSON.stringify(err)}`);
    }
  }

  static onForeground(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.onForeground();
    } catch (err) {
      console.error(`[NativeBridge] onForeground failed: ${JSON.stringify(err)}`);
    }
  }

  static shutdown(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.shutdown();
    } catch (err) {
      console.error(`[NativeBridge] shutdown failed: ${JSON.stringify(err)}`);
    }
  }

  static sendImeText(text: string): void {
    if (!NativeBridge.isReady() || text.length === 0) {
      return;
    }
    try {
      runeNapi.sendImeText(text);
    } catch (err) {
      console.error(`[NativeBridge] sendImeText failed: ${JSON.stringify(err)}`);
    }
  }

  static setImeComposing(text: string): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setImeComposing(text);
    } catch (err) {
      console.error(`[NativeBridge] setImeComposing failed: ${JSON.stringify(err)}`);
    }
  }

  static deleteSurrounding(before: number, after: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.deleteSurrounding(Math.max(0, Math.trunc(before)), Math.max(0, Math.trunc(after)));
    } catch (err) {
      console.error(`[NativeBridge] deleteSurrounding failed: ${JSON.stringify(err)}`);
    }
  }

  static setAppDirs(configDir: string, dataDir: string, cacheDir: string): void {
    if (!NativeBridge.isReady() || configDir.length === 0 || dataDir.length === 0 || cacheDir.length === 0) {
      return;
    }
    try {
      runeNapi.setAppDirs(configDir, dataDir, cacheDir);
    } catch (err) {
      console.error(`[NativeBridge] setAppDirs failed: ${JSON.stringify(err)}`);
    }
  }

  static finishIme(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.finishIme();
    } catch (err) {
      console.error(`[NativeBridge] finishIme failed: ${JSON.stringify(err)}`);
    }
  }

  static cancelIme(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.cancelIme();
    } catch (err) {
      console.error(`[NativeBridge] cancelIme failed: ${JSON.stringify(err)}`);
    }
  }

  static dispatchTouch(action: number, pointerId: number, x: number, y: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.dispatchTouch(action, pointerId, x, y);
    } catch (err) {
      console.error(`[NativeBridge] dispatchTouch failed: ${JSON.stringify(err)}`);
    }
  }

  static dispatchMouse(action: number, button: number, x: number, y: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.dispatchMouse(action, button, x, y);
    } catch (err) {
      console.error(`[NativeBridge] dispatchMouse failed: ${JSON.stringify(err)}`);
    }
  }

  static dispatchAxis(x: number, y: number, dx: number, dy: number, pinchScale: number, phase: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.dispatchAxis(x, y, dx, dy, pinchScale, phase);
    } catch (err) {
      console.error(`[NativeBridge] dispatchAxis failed: ${JSON.stringify(err)}`);
    }
  }

  static dispatchKey(action: number, keyCode: number, modsMask: number, text: string): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.dispatchKey(action, keyCode, modsMask, text);
    } catch (err) {
      console.error(`[NativeBridge] dispatchKey failed: ${JSON.stringify(err)}`);
    }
  }

  static setFocus(focused: boolean): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setFocus(focused);
    } catch (err) {
      console.error(`[NativeBridge] setFocus failed: ${JSON.stringify(err)}`);
    }
  }

  static openFile(path: string): void {
    if (!NativeBridge.isReady() || path.length === 0) {
      return;
    }
    try {
      runeNapi.openFile(path);
    } catch (err) {
      console.error(`[NativeBridge] openFile failed: ${JSON.stringify(err)}`);
    }
  }

  static setOpenUrlHandler(handler: (url: string) => boolean): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setOpenUrlHandler(handler);
    } catch (err) {
      console.error(`[NativeBridge] setOpenUrlHandler failed: ${JSON.stringify(err)}`);
    }
  }

  static answerFileDialog(id: number, cancelled: boolean, pathsJoined: string): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.answerFileDialog(id, cancelled, pathsJoined);
    } catch (err) {
      console.error(`[NativeBridge] answerFileDialog failed: ${JSON.stringify(err)}`);
    }
  }

  static getCursor(): number {
    if (!NativeBridge.isReady()) {
      return 0;
    }
    try {
      return runeNapi.getCursor();
    } catch (_err) {
      return 0;
    }
  }

  static pollFileDialog(): FileDialogRequestInfo | undefined {
    if (!NativeBridge.isReady()) {
      return undefined;
    }
    try {
      return runeNapi.pollFileDialog();
    } catch (_err) {
      return undefined;
    }
  }

  static bindSurface(nodeContent: object): number {
    if (!NativeBridge.isReady()) {
      return -1;
    }
    try {
      runeNapi.bindSurface(nodeContent);
      return 0;
    } catch (err) {
      console.error(`[NativeBridge] bindSurface failed: ${JSON.stringify(err)}`);
      return -2;
    }
  }

  static unbindSurface(): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.unbindSurface();
    } catch (err) {
      console.error(`[NativeBridge] unbindSurface failed: ${JSON.stringify(err)}`);
    }
  }

  static setSurfaceOrigin(xVp: number, yVp: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setSurfaceOrigin(xVp, yVp);
    } catch (err) {
      console.error(`[NativeBridge] setSurfaceOrigin failed: ${JSON.stringify(err)}`);
    }
  }

  static setKeyboardInset(pointsVp: number): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setKeyboardInset(pointsVp);
    } catch (err) {
      console.error(`[NativeBridge] setKeyboardInset failed: ${JSON.stringify(err)}`);
    }
  }

  static setDarkMode(dark: boolean): void {
    if (!NativeBridge.isReady()) {
      return;
    }
    try {
      runeNapi.setDarkMode(dark);
    } catch (err) {
      console.error(`[NativeBridge] setDarkMode failed: ${JSON.stringify(err)}`);
    }
  }
}
