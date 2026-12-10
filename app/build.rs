//! Embeds the Prism icon and version info into the Windows executable.

fn main() {
    println!("cargo:rerun-if-changed=../assets/logo/prism.ico");
    #[cfg(windows)]
    {
        let mut res = winresource::WindowsResource::new();
        res.set_icon("../assets/logo/prism.ico");
        res.set("FileDescription", "Prism");
        res.set("ProductName", "Prism");
        // A missing resource compiler should not break the build; the window icon
        // is still set at runtime.
        if let Err(e) = res.compile() {
            println!("cargo:warning=Could not embed the Windows icon: {e}");
        }
    }
}
