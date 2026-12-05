//! `exmbo-run`: the CLI front end for the Rust port. `run.py` calls it instead of a
//! `scripts/*.py` file (or through `scripts/port_api.py` for library-style calls), and the
//! equivalence tests call it as the Rust side of every comparison.

use std::ffi::OsString;
use std::process::ExitCode;

fn main() -> ExitCode {
    let args: Vec<OsString> = std::env::args_os().skip(1).collect();
    match args.first().and_then(|arg| arg.to_str()) {
        None | Some("-h") | Some("--help") => {
            print!("{}", port_core::steps::help());
            ExitCode::SUCCESS
        }
        Some("--list") => {
            for step in port_core::steps::STEPS {
                println!("{step}");
            }
            ExitCode::SUCCESS
        }
        Some(step) => {
            if args.get(1).and_then(|arg| arg.to_str()) == Some("--help") {
                match port_core::steps::usage(step) {
                    Some(usage) => {
                        println!("usage: exmbo-run {usage}");
                        return ExitCode::SUCCESS;
                    }
                    None => {
                        eprintln!("error: unknown step {step:?}");
                        return ExitCode::from(2);
                    }
                }
            }
            match port_core::steps::run(step, &args[1..]) {
                Ok(()) => ExitCode::SUCCESS,
                Err(error) => {
                    if !matches!(error, port_core::Error::Printed) {
                        eprintln!("error: {error}");
                    }
                    if matches!(error, port_core::Error::Usage(_)) {
                        if let Some(usage) = port_core::steps::usage(step) {
                            eprintln!("usage: exmbo-run {usage}");
                        }
                    }
                    ExitCode::from(error.exit_code() as u8)
                }
            }
        }
    }
}
