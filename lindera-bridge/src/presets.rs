use std::collections::{HashMap, HashSet};
use std::num::NonZeroUsize;

use icu_properties::CodePointMapData;
use icu_properties::props::{GeneralCategory, GeneralCategoryGroup};
use lindera::LinderaResult;
use lindera::analysis::character_filter::mapping::MappingCharacterFilter;
use lindera::analysis::token_filter::TokenFilter;
use lindera::analysis::token_filter::japanese_base_form::JapaneseBaseFormTokenFilter;
use lindera::analysis::token_filter::japanese_katakana_stem::JapaneseKatakanaStemTokenFilter;
use lindera::analysis::token_filter::japanese_reading_form::JapaneseReadingFormTokenFilter;
use lindera::analysis::token_filter::japanese_stop_tags::JapaneseStopTagsTokenFilter;
use lindera::analysis::token_filter::korean_decompound::{
    KoreanDecompoundMode, KoreanDecompoundTokenFilter,
};
use lindera::analysis::token_filter::korean_reading_form::KoreanReadingFormTokenFilter;
use lindera::analysis::token_filter::korean_stop_tags::KoreanStopTagsTokenFilter;
use lindera::analysis::token_filter::stop_words::StopWordsTokenFilter;
use lindera::analysis::tokenizer::Tokenizer;
use lindera::analysis::worker::AnalysisWorker;
use lindera::mode::{Mode, Penalty};
use lindera::segmenter::Segmenter;
use lindera::token::Token;
use unicode_normalization::{UnicodeNormalization, char::compose};

use crate::{ANALYSIS_ERROR, Failure, INVALID_ARGUMENT, JAPANESE, KOREAN};

const NONE: i32 = 0;
const NORMAL: i32 = 0;
const DECOMPOSE: i32 = 1;
const DISCARD: i32 = 1;
const SURFACE: i32 = 0;
const BASE_FORM: i32 = 1;
const READING: i32 = 2;

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub(super) enum Language {
    Japanese = JAPANESE,
    Korean = KOREAN,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ObLinderaWorkerOptions {
    normalize_cjk_width: i32,
    mode: i32,
    discard_punctuation: i32,
    decompound_mode: i32,
    stop_tags: i32,
    output_form: i32,
    stop_words: i32,
    katakana_stem: i32,
}

impl ObLinderaWorkerOptions {
    fn validate(&self, language: Language) -> Result<(), Failure> {
        if !matches!(self.normalize_cjk_width, 0 | 1) {
            return Err(Failure::new(INVALID_ARGUMENT, "normalize_cjk_width must be 0 or 1"));
        }
        if !matches!(self.mode, NORMAL | DECOMPOSE) {
            return Err(Failure::new(INVALID_ARGUMENT, "invalid segmentation mode"));
        }
        if self.discard_punctuation != NONE && self.discard_punctuation != language as i32 {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "discard_punctuation must match the language or be NONE",
            ));
        }
        if self.decompound_mode != NONE
            && (self.decompound_mode != DISCARD || language != Language::Korean)
        {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "decompound_mode must be NONE, or DISCARD for Korean",
            ));
        }
        if self.stop_tags != NONE && self.stop_tags != language as i32 {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "stop_tags must be NONE or the dictionary language",
            ));
        }
        if !matches!(self.output_form, SURFACE | BASE_FORM | READING)
            || (self.output_form == BASE_FORM && language != Language::Japanese)
        {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "invalid output_form for the dictionary language",
            ));
        }
        if self.stop_words != NONE
            && (self.stop_words != JAPANESE || language != Language::Japanese)
        {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "stop_words must be NONE, or JAPANESE for Japanese",
            ));
        }
        if !matches!(self.katakana_stem, 0 | 1)
            || (self.katakana_stem == 1 && language != Language::Japanese)
        {
            return Err(Failure::new(
                INVALID_ARGUMENT,
                "katakana_stem must be 0, or 1 for Japanese",
            ));
        }
        Ok(())
    }

    pub(super) fn create_worker(
        &self,
        language: Language,
        shared_segmenter: &Segmenter,
    ) -> Result<AnalysisWorker, Failure> {
        self.validate(language)?;
        let mut segmenter = shared_segmenter.clone();
        segmenter.mode = if self.mode == DECOMPOSE {
            Mode::Decompose(Penalty::default())
        } else {
            Mode::Normal
        };
        let mut tokenizer = Tokenizer::new(segmenter);
        if self.normalize_cjk_width == 1 {
            let filter = cjk_width_filter().map_err(|e| Failure::from_lindera(e, ANALYSIS_ERROR))?;
            tokenizer.append_character_filter(filter.into());
        }
        if self.discard_punctuation != NONE {
            let filter = DiscardPunctuation { language, decompound: self.decompound_mode == DISCARD };
            tokenizer.append_token_filter(filter.into());
        }
        if self.decompound_mode == DISCARD {
            let filter = KoreanDecompoundTokenFilter::new(
                KoreanDecompoundMode::Discard,
                KoreanDecompoundTokenFilter::default_types(),
            );
            tokenizer.append_token_filter(filter.into());
        }
        if self.stop_tags == JAPANESE {
            let tags = word_set(include_str!("../resources/ja_stoptags.txt"));
            tokenizer.append_token_filter(JapaneseStopTagsTokenFilter::new(tags).into());
        } else if self.stop_tags == KOREAN {
            let tags = word_set(include_str!("../resources/ko_stoptags.txt"));
            tokenizer.append_token_filter(KoreanStopTagsTokenFilter::new(tags).into());
        }
        match (self.output_form, language) {
            (BASE_FORM, Language::Japanese) => {
                tokenizer.append_token_filter(JapaneseBaseFormTokenFilter::new().into());
            }
            (READING, Language::Japanese) => {
                tokenizer.append_token_filter(JapaneseReadingFormTokenFilter::new().into());
            }
            (READING, Language::Korean) => {
                tokenizer.append_token_filter(KoreanReadingFormTokenFilter::new().into());
            }
            _ => {}
        }
        if self.stop_words == JAPANESE {
            let words = word_set(include_str!("../resources/ja_stopwords.txt"));
            tokenizer.append_token_filter(StopWordsTokenFilter::new(words).into());
        }
        if self.katakana_stem == 1 {
            let min = NonZeroUsize::new(3).unwrap();
            tokenizer.append_token_filter(JapaneseKatakanaStemTokenFilter::new(min).into());
        }
        Ok(tokenizer.into_worker())
    }
}

fn word_set(data: &str) -> HashSet<String> {
    data.lines()
        .map(str::trim)
        .filter(|line| !line.is_empty() && !line.starts_with('#'))
        .map(str::to_owned)
        .collect()
}

fn cjk_width_filter() -> LinderaResult<MappingCharacterFilter> {
    let mut mapping = HashMap::new();
    // Generate only the single-character mappings used by Lucene's CJKWidthCharFilter.
    for source in ('\u{ff01}'..='\u{ff5e}').chain('\u{ff65}'..='\u{ff9f}') {
        mapping.insert(source.to_string(), source.nfkc().collect());
    }
    // A halfwidth voice mark can follow either a fullwidth or a halfwidth kana.
    for base in ('\u{30a6}'..='\u{30fd}').chain('\u{ff66}'..='\u{ff9d}') {
        let kana = base.nfkc().next().unwrap();
        for (mark, combining) in [('ﾞ', '\u{3099}'), ('ﾟ', '\u{309a}')] {
            if let Some(composed) = compose(kana, combining) {
                mapping.insert(format!("{base}{mark}"), composed.to_string());
            }
        }
    }
    MappingCharacterFilter::new(mapping)
}

#[derive(Clone)]
struct DiscardPunctuation {
    language: Language,
    decompound: bool,
}

impl TokenFilter for DiscardPunctuation {
    fn name(&self) -> &'static str {
        "discard_punctuation"
    }

    fn apply(&self, tokens: &mut Vec<Token<'_>>) -> LinderaResult<()> {
        const DISCARDED: GeneralCategoryGroup = GeneralCategoryGroup::Punctuation
            .union(GeneralCategoryGroup::Symbol)
            .union(GeneralCategoryGroup::Separator)
            .union(GeneralCategoryGroup::Control)
            .union(GeneralCategoryGroup::Format);

        let categories = CodePointMapData::<GeneralCategory>::new();
        let mut removed = 0;
        tokens.retain_mut(|token| {
            // Lucene classifies the first UTF-16 code unit, including a leading surrogate.
            let punctuation = token.surface.encode_utf16().next().is_some_and(|unit| {
                DISCARDED.contains(categories.get32(u32::from(unit)))
                    || (self.language == Language::Korean && unit == 0x318d)
            });
            if punctuation && (!self.decompound || token.get("type") == Some("*")) {
                removed += 1;
                false
            } else {
                token.position -= removed;
                true
            }
        });
        Ok(())
    }
}
