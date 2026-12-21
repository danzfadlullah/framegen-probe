//! State self-test mode 0 (impor AHB) + pesan galat bersama.

use crate::vk::VkContext;
use std::sync::Mutex;

pub struct SelfTest {
    pub ctx: VkContext,
}

impl SelfTest {
    pub fn new() -> Result<Self, String> {
        Ok(Self {
            ctx: VkContext::create()?,
        })
    }
}

static LAST_ERROR: Mutex<String> = Mutex::new(String::new());

pub fn set_last_error(msg: &str) {
    if let Ok(mut g) = LAST_ERROR.lock() {
        *g = msg.to_string();
    }
}

pub fn last_error() -> String {
    LAST_ERROR.lock().map(|g| g.clone()).unwrap_or_default()
}