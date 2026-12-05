fn main() {
    println!("cargo:rerun-if-changed=assets/icon.ico");

    #[cfg(windows)]
    {
        let mut res = winres::WindowsResource::new();
        res.set_icon("assets/icon.ico");
        res.set("ProductName", "VectorNX Setup");
        res.set("FileDescription", "VectorNX Setup");
        res.set("CompanyName", "VectorNX");
        res.set("LegalCopyright", "VectorNX contributors");
        res.set("OriginalFilename", "VectorNX-Setup.exe");
        res.set("ProductVersion", env!("CARGO_PKG_VERSION"));
        res.set("FileVersion", env!("CARGO_PKG_VERSION"));
        res.compile().expect("failed to compile Windows resources");
    }
}
