//! Structured preparation progress from `run.py`.
//!
//! `run.py` writes one JSON object per line:
//! `{"type":"progress","step":n,"steps":N,"name":"…","pct":0-100}`. Older runners emit none;
//! then the launcher keeps the plain "Preparing the game…" text. Malformed events are ignored.

use serde_json::Value;

use crate::core::i18n::tr_fmt;

/// Longest stage name shown (longer names are cut on a character boundary).
pub const MAX_NAME: usize = 80;

/// The prep stages, in the order `run.py` runs them. The third field marks a stage that only
/// some runs have; `steps` says how many the run really emitted.
const STAGES: &[(&str, f32, f32, bool)] = &[
    // (Linux seconds, Windows seconds, conditional)
    ("Reading the game image", 0.47, 2.9, false),
    ("Linking the C runtime", 0.45, 2.3, false),
    ("Linking game modules", 0.46, 3.1, false),
    ("Protecting function starts", 0.0, 1.0, true),
    ("Preparing CPU compatibility", 0.0, 0.5, true),
    ("Reading the content profile", 0.02, 0.13, false),
    ("Applying patches", 0.09, 0.26, false),
    ("Starting the game", 0.1, 0.1, false),
];

/// One preparation update, already clamped and sized.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Progress {
    pub step: u32,
    pub steps: u32,
    pub name: String,
    pub pct: u8,
    /// The whole preparation, weighted by the stage times; 0..=100.
    pub overall: u8,
}

impl Progress {
    /// Parses a progress line, or `None` when the line is not one.
    pub fn from_line(line: &str) -> Option<Self> {
        let value: Value = serde_json::from_str(line).ok()?;
        if value.get("type")?.as_str()? != "progress" {
            return None;
        }
        let steps = value.get("steps")?.as_u64()?.clamp(1, 64) as u32;
        let step = value.get("step")?.as_u64()?.clamp(1, u64::from(steps)) as u32;
        let pct = value
            .get("pct")
            .and_then(Value::as_i64)
            .unwrap_or(0)
            .clamp(0, 100) as u8;
        let name = clean_name(value.get("name")?.as_str()?);
        let overall = overall(step, steps, &name, pct);
        Some(Self {
            step,
            steps,
            name,
            pct,
            overall,
        })
    }

    /// The status line: the whole preparation percentage, as the first screen shows it.
    pub fn status(&self, lang: &str) -> String {
        tr_fmt(lang, "Preparing… {}%", &[&self.overall.to_string()])
    }
}

/// Whether a line is an exact progress event (the same shape [`Progress::from_line`] accepts).
/// A line that merely mentions progress—an error saying `"text":"progress"`, or a truncated
/// event—is a real log line and is not hidden.
pub fn looks_like_progress(line: &str) -> bool {
    line.trim_start().starts_with('{') && Progress::from_line(line).is_some()
}

fn clean_name(name: &str) -> String {
    let cleaned: String = name.chars().filter(|c| !c.is_control()).collect();
    let cleaned = cleaned.trim();
    if cleaned.chars().count() <= MAX_NAME {
        return cleaned.to_string();
    }
    cleaned.chars().take(MAX_NAME).collect()
}

/// The stages a run of `steps` stages actually has: the conditional stages are kept only when
/// the run's count shows them.
fn stages(steps: u32) -> Vec<&'static str> {
    let mut all: Vec<&'static str> = Vec::new();
    for (name, _, _, conditional) in STAGES {
        let keep = match *name {
            "Protecting function starts" => steps >= 7,
            "Preparing CPU compatibility" => steps >= 8,
            _ => true,
        };
        if !*conditional || keep {
            all.push(name);
        }
    }
    all.truncate(steps as usize);
    all
}

fn seconds(name: &str) -> f32 {
    STAGES
        .iter()
        .find(|(stage, _, _, _)| *stage == name)
        .map_or(
            0.5,
            |(_, linux, windows, _)| {
                if cfg!(windows) {
                    *windows
                } else {
                    *linux
                }
            },
        )
}

fn overall(step: u32, steps: u32, name: &str, pct: u8) -> u8 {
    let list = stages(steps);
    if list.is_empty() {
        return pct;
    }
    let index = (step.saturating_sub(1) as usize).min(list.len() - 1);
    let total: f32 = list.iter().map(|stage| seconds(stage)).sum();
    if total <= 0.0 {
        return pct;
    }
    let before: f32 = list[..index].iter().map(|stage| seconds(stage)).sum();
    let current = seconds(list.get(index).copied().unwrap_or(name));
    let value = (before + current * f32::from(pct) / 100.0) / total * 100.0;
    value.round().clamp(0.0, 100.0) as u8
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_progress_line_is_read_and_clamped() {
        let p = Progress::from_line(
            "{\"type\":\"progress\",\"step\":2,\"steps\":6,\"name\":\"Linking the C runtime\",\"pct\":50}\n",
        )
        .unwrap();
        assert_eq!((p.step, p.steps, p.pct), (2, 6, 50));
        assert_eq!(p.name, "Linking the C runtime");
        assert!(p.overall > 0 && p.overall < 100, "{}", p.overall);

        let clamped = Progress::from_line(
            "{\"type\":\"progress\",\"step\":99,\"steps\":0,\"name\":\"x\",\"pct\":999}",
        )
        .unwrap();
        assert_eq!((clamped.step, clamped.steps, clamped.pct), (1, 1, 100));
    }

    #[test]
    fn a_long_or_control_name_is_cut_safely() {
        let name = "é".repeat(200);
        let p = Progress::from_line(&format!(
            "{{\"type\":\"progress\",\"step\":1,\"steps\":6,\"name\":\"{name}\\u0001\",\"pct\":0}}"
        ))
        .unwrap();
        assert_eq!(p.name.chars().count(), MAX_NAME);
        assert!(!p.name.contains('\u{1}'));
    }

    #[test]
    fn malformed_or_other_lines_are_ignored() {
        assert!(Progress::from_line("not json").is_none());
        assert!(Progress::from_line("{\"type\":\"line\",\"text\":\"hello\"}").is_none());
        assert!(Progress::from_line("{\"type\":\"progress\"}").is_none());
        assert!(!looks_like_progress("hello"));
        assert!(!looks_like_progress(
            "{\"type\":\"error\",\"text\":\"progress\"}"
        ));
        assert!(!looks_like_progress("{\"type\":\"progress\""));
        assert!(looks_like_progress(
            "{\"type\":\"progress\",\"step\":1,\"steps\":1,\"name\":\"x\",\"pct\":0}"
        ));
    }

    #[test]
    fn the_overall_percentage_uses_the_stage_times() {
        // On Linux the first stage is short and "Applying patches" is near the end.
        let first = Progress::from_line(
            "{\"type\":\"progress\",\"step\":1,\"steps\":6,\"name\":\"Reading the game image\",\"pct\":100}",
        )
        .unwrap();
        let last = Progress::from_line(
            "{\"type\":\"progress\",\"step\":5,\"steps\":6,\"name\":\"Applying patches\",\"pct\":100}",
        )
        .unwrap();
        assert!(first.overall < 50, "{}", first.overall);
        assert!(last.overall > 80, "{}", last.overall);
        assert_eq!(
            Progress::from_line(
                "{\"type\":\"progress\",\"step\":6,\"steps\":6,\"name\":\"Starting the game\",\"pct\":100}"
            )
            .unwrap()
            .overall,
            100
        );
    }
}
