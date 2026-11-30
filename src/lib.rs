//! XeInkling: Inkling-2-Mini on the Intel Arc Pro B60.
pub mod engine;
pub mod ffi;
pub mod loader;
pub mod sched;
pub mod spec;
pub use engine::{Engine, VOCAB_U};
