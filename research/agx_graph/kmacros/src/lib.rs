// kunit_tests: the host build drops the test modules.
use proc_macro::TokenStream;
#[proc_macro_attribute]
pub fn kunit_tests(_: TokenStream, _: TokenStream) -> TokenStream { TokenStream::new() }
