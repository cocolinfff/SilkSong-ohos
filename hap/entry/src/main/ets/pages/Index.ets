import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN: number = 0x3301;
const TAG: string = 'SilkSongM1';

// `libraryname: 'entry'` makes ArkUI load libentry.so and hand it the native
// OH_NativeXComponent, so the surface lifecycle arrives through
// OH_NativeXComponent_Callback in entry_probe.cpp (onLoad is the ArkTS-side
// notification that native loading is complete).  ArkTS deliberately does not
// import libentry.so: the module must be initialised by the XComponent.
//
// The XComponent is the only node in the window: full-bleed on a black
// background, no debug overlay.  On HarmonyOS PC the surface only receives key
// events while its node holds focus, so it is made focusable, set as the
// default focus target and explicitly focused once the native library loads.
@Entry
@Component
struct Index {
  build() {
    Stack({ alignContent: Alignment.Center }) {
      XComponent({
        id: 'silksong_surface',
        type: XComponentType.SURFACE,
        libraryname: 'entry'
      })
        .width('100%')
        .height('100%')
        .focusable(true)
        .defaultFocus(true)
        .focusOnTouch(true)
        .onLoad(() => {
          hilog.info(DOMAIN, TAG, 'libentry.so loaded by XComponent silksong_surface');
          try {
            this.getUIContext().getFocusController().requestFocus('silksong_surface');
          } catch (e) {
            hilog.warn(DOMAIN, TAG, 'requestFocus failed: %{public}s', JSON.stringify(e));
          }
        })
    }
    .width('100%')
    .height('100%')
    .backgroundColor('#000000')
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM,
      SafeAreaEdge.START, SafeAreaEdge.END])
  }
}
