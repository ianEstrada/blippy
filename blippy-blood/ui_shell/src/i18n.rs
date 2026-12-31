//! Thin UI language shim backed by Blood/C11 (`bb_user_lang_id`).

use std::sync::atomic::{AtomicU8, Ordering};

use serde::{Deserialize, Serialize};

use crate::bridge;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Lang {
    Es,
    En,
    Pt,
}

impl Lang {
    pub const ALL: [Lang; 3] = [Lang::Es, Lang::En, Lang::Pt];

    pub fn name(self) -> &'static str {
        match self {
            Lang::Es => "Español",
            Lang::En => "English",
            Lang::Pt => "Português",
        }
    }

    fn system() -> Lang {
        match unsafe { bridge::bb_user_lang_id() } {
            0 => Lang::Es,
            2 => Lang::Pt,
            _ => Lang::En,
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Debug, Default)]
#[serde(rename_all = "lowercase")]
pub enum Language {
    #[default]
    Auto,
    Es,
    En,
    Pt,
}

impl Language {
    pub fn resolve(self) -> Lang {
        match self {
            Language::Auto => Lang::system(),
            Language::Es => Lang::Es,
            Language::En => Lang::En,
            Language::Pt => Lang::Pt,
        }
    }
}

impl From<Lang> for Language {
    fn from(l: Lang) -> Self {
        match l {
            Lang::Es => Language::Es,
            Lang::En => Language::En,
            Lang::Pt => Language::Pt,
        }
    }
}

static CURRENT: AtomicU8 = AtomicU8::new(Lang::Es as u8);

pub fn set(choice: Language) {
    CURRENT.store(choice.resolve() as u8, Ordering::Relaxed);
}

pub fn lang() -> Lang {
    match CURRENT.load(Ordering::Relaxed) {
        1 => Lang::En,
        2 => Lang::Pt,
        _ => Lang::Es,
    }
}

pub fn pick<T>(es: T, en: T, pt: T) -> T {
    match lang() {
        Lang::Es => es,
        Lang::En => en,
        Lang::Pt => pt,
    }
}

macro_rules! tr {
    ($es:expr, $en:expr, $pt:expr $(,)?) => {
        $crate::i18n::pick($es, $en, $pt)
    };
}

macro_rules! trf {
    ($es:literal, $en:literal, $pt:literal $(, $arg:expr)* $(,)?) => {
        match $crate::i18n::lang() {
            $crate::i18n::Lang::Es => format!($es $(, $arg)*),
            $crate::i18n::Lang::En => format!($en $(, $arg)*),
            $crate::i18n::Lang::Pt => format!($pt $(, $arg)*),
        }
    };
}

pub(crate) use {tr, trf};
