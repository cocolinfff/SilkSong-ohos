// libentry.so currently exposes no JS-callable functions: the surface events
// arrive through OH_NativeXComponent_Callback.  This stub exists so a later M1
// iteration can import 'libentry.so' from ArkTS without a separate types file
// (copy this directory to entry/oh_modules/libentry.so first).
export {};
