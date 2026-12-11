// Links the weld shared library: from WELD_LIB_DIR when set, else from the linker's usual search. On Windows its import
// library is weld_shared.lib, beside the static weld.lib.
fn main() {
    println!("cargo:rerun-if-env-changed=WELD_LIB_DIR");
    if let Ok(dir) = std::env::var("WELD_LIB_DIR") {
        println!("cargo:rustc-link-search=native={dir}");
    }
    let name = if std::env::var("CARGO_CFG_WINDOWS").is_ok() {
        "weld_shared"
    } else {
        "weld"
    };
    println!("cargo:rustc-link-lib=dylib={name}");
}
