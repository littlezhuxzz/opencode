//! OpenHarmony / HarmonyOS NEXT cdylib entrypoint hosting OpenCode (Rune) Desktop.

#[global_allocator]
static ALLOC: procwatch::alloc::Counting<opencode_desktop::OomGuard<std::alloc::System>> =
    procwatch::alloc::Counting::new(opencode_desktop::OomGuard(std::alloc::System));

rune::rune_ohos_main!(opencode_desktop::run_native);
