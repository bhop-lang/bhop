//! Owned serde_json baseline for ../json_codec/.
//!
//! Compact String output matches BunnyHopper's owned str output. Default serde_json
//! features deliberately retain Value's default BTreeMap object representation;
//! object iteration order can therefore differ without changing JSON values.
use serde::{de::DeserializeOwned, Deserialize, Serialize};
use std::{error::Error, hint::black_box, io::Write, time::Instant};

#[cfg(feature = "documents")]
mod documents;

type Result<T> = std::result::Result<T, Box<dyn Error>>;

#[derive(Serialize, Deserialize)]
struct Meta {
    score: i64,
    city: String,
}

#[derive(Serialize, Deserialize)]
struct Record {
    id: i64,
    name: String,
    active: bool,
    tags: Vec<String>,
    meta: Meta,
    body: String,
}

trait ArrayLen {
    fn array_len(&self) -> usize;
}

impl<T> ArrayLen for Vec<T> {
    fn array_len(&self) -> usize {
        self.len()
    }
}

impl ArrayLen for serde_json::Value {
    fn array_len(&self) -> usize {
        #[cfg(feature = "documents")]
        if self.is_object() {
            // Each pinned object has one top-level array.
            return self
                .as_object()
                .unwrap()
                .values()
                .find_map(Self::as_array)
                .unwrap()
                .len();
        }
        self.as_array()
            .expect("expected top-level JSON array")
            .len()
    }
}

fn bench<T: DeserializeOwned + Serialize + ArrayLen>(
    source: &str,
    mode: &str,
    iterations: usize,
) -> Result<()> {
    if mode == "emit" {
        let value: T = serde_json::from_str(source)?;
        let output = serde_json::to_string(&value)?;
        std::io::stdout().lock().write_all(output.as_bytes())?;
        return Ok(());
    }

    let (elapsed_ns, checksum, units, output_bytes) = if mode == "decode" {
        // One full untimed warmup, including destruction.
        let warmup: T = serde_json::from_str(black_box(source))?;
        let units = black_box(&warmup).array_len();
        drop(black_box(warmup));
        let mut checksum = 0usize;
        let clock = Instant::now();
        for _ in 0..iterations {
            let value: T = serde_json::from_str(black_box(source))?;
            checksum += black_box(&value).array_len();
            // Destruction belongs to the operation, not the next measurement.
            drop(black_box(value));
        }
        (clock.elapsed().as_nanos(), checksum, units, 0)
    } else {
        // Encode-source parsing and one full encoding warmup are untimed.
        let value: T = serde_json::from_str(source)?;
        let warmup = serde_json::to_string(black_box(&value))?;
        let units = black_box(&warmup).len();
        drop(black_box(warmup));
        let mut checksum = 0usize;
        let clock = Instant::now();
        for _ in 0..iterations {
            let output = serde_json::to_string(black_box(&value))?;
            checksum += black_box(&output).len();
            drop(black_box(output));
        }
        (clock.elapsed().as_nanos(), checksum, units, units)
    };

    println!(
        "{}",
        serde_json::json!({
            "elapsed_ns": elapsed_ns,
            "checksum": checksum,
            "units_per_op": units,
            "output_bytes": output_bytes,
        })
    );
    Ok(())
}

fn run() -> Result<()> {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 6 {
        return Err("args: case representation mode path iterations".into());
    }
    let (case, representation, mode) = (args[1].as_str(), args[2].as_str(), args[3].as_str());
    if !(matches!(case, "numbers" | "strings" | "records")
        || cfg!(feature = "documents") && matches!(case, "canada" | "citm_catalog" | "twitter"))
    {
        return Err("unknown case".into());
    }
    if !matches!(mode, "emit" | "decode" | "encode") {
        return Err("unknown benchmark mode".into());
    }
    let iterations: usize = args[5].parse()?;
    if iterations == 0 {
        return Err("positive iterations required".into());
    }
    // Reading and initial whole-input UTF-8 validation are outside timing.
    // Both codecs receive validated strings. Timed parsing checks JSON
    // syntax and escapes without revalidating the input's UTF-8.
    let source = std::fs::read_to_string(&args[4])?;
    match representation {
        "dynamic" => bench::<serde_json::Value>(&source, mode, iterations),
        "typed" => match case {
            "numbers" => bench::<Vec<i64>>(&source, mode, iterations),
            "strings" => bench::<Vec<String>>(&source, mode, iterations),
            "records" => bench::<Vec<Record>>(&source, mode, iterations),
            #[cfg(feature = "documents")]
            "canada" => bench::<documents::Canada>(&source, mode, iterations),
            #[cfg(feature = "documents")]
            "citm_catalog" => bench::<documents::Catalog>(&source, mode, iterations),
            #[cfg(feature = "documents")]
            "twitter" => bench::<documents::Twitter>(&source, mode, iterations),
            _ => unreachable!(),
        },
        _ => Err("unknown representation".into()),
    }
}

fn main() {
    if let Err(error) = run() {
        eprintln!("serde_json benchmark failed: {error}");
        std::process::exit(1);
    }
}
