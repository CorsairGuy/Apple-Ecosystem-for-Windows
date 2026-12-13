//! Everything the mockup remembers between frames.

use std::collections::BTreeMap;

use crate::data::{self, Kind};

pub struct State {
    /// Index into [`data::SECTIONS`].
    pub active: usize,
    /// Text of the sidebar search.
    pub query: String,
    /// Theme of the app: 0 is Auto, 1 is Light, 2 is Dark.
    pub theme: usize,
    /// Which layout proposal to draw: 0 is the shipped one, 1..3 are the
    /// alternatives shown for comparison.
    pub variant: u8,
    pub airplay: bool,
    pub live: bool,
    pub primary: bool,
    pub offline: bool,
    /// Text of the editable fields, by key.
    pub fields: BTreeMap<&'static str, String>,
}

impl Default for State {
    fn default() -> Self {
        let fields = data::FIELDS.iter().map(|(key, value)| (*key, (*value).to_string())).collect();
        Self {
            active: 0,
            query: String::new(),
            theme: 0,
            variant: 0,
            airplay: true,
            live: true,
            primary: true,
            offline: false,
            fields,
        }
    }
}

impl State {
    /// The switch behind `kind`.
    pub fn switch(&mut self, kind: Kind) -> &mut bool {
        match kind {
            Kind::AirPlay => &mut self.airplay,
            Kind::Live => &mut self.live,
            Kind::Primary => &mut self.primary,
            Kind::Offline => &mut self.offline,
        }
    }
}
