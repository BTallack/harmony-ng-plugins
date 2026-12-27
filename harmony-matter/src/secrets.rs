//! Where hub tokens come from.
//!
//! A token is never printed, logged or written to disk by this program.

use std::fmt;

/// A hub bearer token. `Debug` does not show it.
#[derive(Clone)]
pub struct Token(String);

impl Token {
    /// Accepts printable ASCII without spaces only, so a token can never smuggle a line
    /// break into an HTTP header.
    pub fn new(value: &str) -> Result<Self, String> {
        let value = value.trim();
        if value.is_empty() {
            return Err("token is empty".to_string());
        }
        if !value.bytes().all(|b| b.is_ascii_graphic()) {
            return Err("token has characters that are not allowed".to_string());
        }
        Ok(Token(value.to_string()))
    }

    /// The token itself, for the `Authorization` header only.
    pub fn expose(&self) -> &str {
        &self.0
    }
}

impl fmt::Debug for Token {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("Token(<hidden>)")
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum TokenSource {
    /// Environment variable with this name.
    Env(String),
    /// A file that holds only the token .
    File(std::path::PathBuf),
}

/// Errors name the source, never the value.
pub fn load(source: &TokenSource) -> Result<Token, String> {
    match source {
        TokenSource::Env(name) => {
            let value = std::env::var(name)
                .map_err(|_| format!("environment variable {name} is not set"))?;
            Token::new(&value).map_err(|e| format!("environment variable {name}: {e}"))
        }
        TokenSource::File(path) => {
            let value = std::fs::read_to_string(path)
                .map_err(|e| format!("token file {}: {e}", path.display()))?;
            Token::new(&value).map_err(|e| format!("token file {}: {e}", path.display()))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn token_is_hidden_in_debug_output() {
        let token = Token::new(" pat_abc123\r\n").unwrap();
        assert_eq!(token.expose(), "pat_abc123");
        assert!(!format!("{token:?}").contains("abc123"));
    }

    #[test]
    fn token_rejects_header_injection() {
        assert!(Token::new("pat_a\r\nX-Evil: 1").is_err());
        assert!(Token::new("pat a").is_err());
        assert!(Token::new("  ").is_err());
    }

    #[test]
    fn env_source_reports_the_name_not_the_value() {
        let err = load(&TokenSource::Env("HARMONY_MATTER_TEST_UNSET".into())).unwrap_err();
        assert!(err.contains("HARMONY_MATTER_TEST_UNSET"));
    }
}
