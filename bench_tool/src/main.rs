#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod analysis;
mod cli;
mod constants;
mod detect;
mod hash;
mod manifest;
mod report;
mod runner;
mod staging;
mod sysinfo;
mod ui;
mod visual;

fn main() {
    let args: Vec<String> = std::env::args().collect();

    // If invoked with CLI arguments on Windows, attach to parent console so stdout/stderr are visible
    #[cfg(windows)]
    if args.len() > 1 {
        #[link(name = "kernel32")]
        extern "system" {
            fn AttachConsole(dw_process_id: u32) -> i32;
        }
        unsafe {
            // ATTACH_PARENT_PROCESS = 0xFFFFFFFF
            AttachConsole(0xFFFF_FFFF);
        }
    }

    let opts = match cli::parse_args(&args) {
        Ok(o) => o,
        Err(e) => {
            eprintln!("Error: {}", e);
            std::process::exit(2);
        }
    };

    if opts.show_help || opts.show_version || opts.headless {
        std::process::exit(cli::run_headless(&opts));
    }

    if let Err(e) = ui::run_gui(opts) {
        eprintln!("Error launching GUI: {}", e);
        std::process::exit(1);
    }
}
