//! Browser login through Authelia: OpenID Connect authorization code flow with PKCE.
//!
//! The viewer pages redirect to `/auth/login`, which sends the browser to Authelia. Authelia
//! only lets in members of the `timelapse` group (see its `authorization_policies`), then
//! returns to `/auth/callback`. There the code is exchanged for an ID token, and the user
//! gets an encrypted session cookie, so no session store is needed. The camera endpoints
//! don't use any of this.

use std::env;
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::Context;
use axum::{
    extract::{Query, Request, State},
    http::{HeaderMap, StatusCode, Uri},
    middleware::Next,
    response::{IntoResponse, Redirect, Response},
};
use axum_extra::extract::cookie::{Cookie, Key, PrivateCookieJar, SameSite};
use chrono::Utc;
use openidconnect::{
    AuthorizationCode, ClientId, ClientSecret, CsrfToken, EndpointMaybeSet, EndpointNotSet,
    EndpointSet, IssuerUrl, Nonce, PkceCodeChallenge, PkceCodeVerifier, RedirectUrl, Scope,
    TokenResponse,
    core::{CoreAuthenticationFlow, CoreClient, CoreProviderMetadata},
    reqwest,
};
use serde::{Deserialize, Serialize};
use tokio::sync::Mutex;
use tracing::{info, warn};

use crate::{AppError, AppState, viewer};

const SESSION_COOKIE: &str = "timelapse_session";
/// Cookies are per host, not per port, so these names must not clash with other apps
/// running on localhost.
const LOGIN_COOKIE: &str = "timelapse_login";
const SESSION_TTL: Duration = Duration::from_secs(12 * 60 * 60);
/// How long a user has to get through Authelia's login form.
const LOGIN_TTL: Duration = Duration::from_secs(10 * 60);
/// Re-fetch Authelia's discovery document (and so its signing keys) this often.
const PROVIDER_TTL: Duration = Duration::from_secs(60 * 60);

type OidcClient = CoreClient<
    EndpointSet,
    EndpointNotSet,
    EndpointNotSet,
    EndpointNotSet,
    EndpointMaybeSet,
    EndpointMaybeSet,
>;

pub struct Auth {
    issuer: IssuerUrl,
    client_id: ClientId,
    client_secret: ClientSecret,
    redirect_url: RedirectUrl,
    /// PUBLIC_URL without a trailing slash. Logins always start here, whatever host the
    /// viewer was opened on: the login cookie has to be on the host the callback goes to.
    public_url: String,
    /// Browsers drop `Secure` cookies sent over plain HTTP, except on localhost in some of
    /// them, so only set it when the server is reached over HTTPS.
    secure_cookies: bool,
    /// Generated at startup: a restart logs everyone out, but getting back in only takes a
    /// redirect through Authelia while its own session lasts.
    key: Key,
    http: reqwest::Client,
    provider: Mutex<Option<(Instant, Arc<OidcClient>)>>,
}

/// The logged-in user, added to the request by `require_login`.
#[derive(Clone)]
pub struct User {
    pub name: String,
}

#[derive(Serialize, Deserialize)]
struct Session {
    user: String,
    expires: i64,
}

/// What `/auth/callback` needs to finish the login `/auth/login` started.
#[derive(Serialize, Deserialize)]
struct PendingLogin {
    state: String,
    nonce: String,
    pkce_verifier: String,
    return_to: String,
}

impl Auth {
    /// Reads the settings only; Authelia is first contacted on the first login, so the
    /// cameras can upload even while it is unreachable.
    pub fn from_env() -> anyhow::Result<Self> {
        let var = |name: &str| env::var(name).with_context(|| format!("{name} must be set"));

        let issuer = IssuerUrl::new(var("OIDC_ISSUER_URL")?).context("invalid OIDC_ISSUER_URL")?;
        let secret_file = var("OIDC_CLIENT_SECRET_FILE")?;
        let client_secret = std::fs::read_to_string(&secret_file)
            .with_context(|| format!("failed to read {secret_file}"))?
            .trim()
            .to_string();
        let public_url = var("PUBLIC_URL")?.trim_end_matches('/').to_string();
        let redirect_url = RedirectUrl::new(format!("{public_url}/auth/callback"))
            .context("invalid PUBLIC_URL")?;

        let http = reqwest::ClientBuilder::new()
            // Following redirects would let a misbehaving provider point requests anywhere.
            .redirect(reqwest::redirect::Policy::none())
            .timeout(Duration::from_secs(10))
            .build()?;

        Ok(Self {
            issuer,
            client_id: ClientId::new(var("OIDC_CLIENT_ID")?),
            client_secret: ClientSecret::new(client_secret),
            secure_cookies: public_url.starts_with("https://"),
            redirect_url,
            public_url,
            key: Key::generate(),
            http,
            provider: Mutex::new(None),
        })
    }

    async fn client(&self) -> Result<Arc<OidcClient>, AppError> {
        let mut provider = self.provider.lock().await;
        if let Some((fetched, client)) = provider.as_ref()
            && fetched.elapsed() < PROVIDER_TTL
        {
            return Ok(client.clone());
        }

        match CoreProviderMetadata::discover_async(self.issuer.clone(), &self.http).await {
            Ok(metadata) => {
                let client = Arc::new(
                    CoreClient::from_provider_metadata(
                        metadata,
                        self.client_id.clone(),
                        Some(self.client_secret.clone()),
                    )
                    .set_redirect_uri(self.redirect_url.clone()),
                );
                *provider = Some((Instant::now(), client.clone()));
                Ok(client)
            }
            Err(err) => {
                warn!("OIDC discovery at {} failed: {err}", self.issuer.as_str());
                // Better slightly outdated than not being able to log in at all.
                match provider.as_ref() {
                    Some((_, client)) => Ok(client.clone()),
                    None => Err(AppError::new(
                        StatusCode::BAD_GATEWAY,
                        "the login server can't be reached, try again later",
                    )),
                }
            }
        }
    }

    fn jar(&self, headers: &HeaderMap) -> PrivateCookieJar {
        PrivateCookieJar::from_headers(headers, self.key.clone())
    }

    fn cookie(&self, name: &'static str, value: String, path: &'static str) -> Cookie<'static> {
        Cookie::build((name, value))
            .path(path)
            .http_only(true)
            // Lax, not Strict: the callback is a redirect from Authelia's site, and a
            // Strict cookie wouldn't be sent with it.
            .same_site(SameSite::Lax)
            .secure(self.secure_cookies)
            .build()
    }

    fn session_user(&self, jar: &PrivateCookieJar) -> Option<User> {
        let session: Session = serde_json::from_str(jar.get(SESSION_COOKIE)?.value()).ok()?;
        (session.expires > Utc::now().timestamp()).then_some(User { name: session.user })
    }
}

/// Lets the viewer through with a valid session. Otherwise pages redirect to the login, and
/// images (loaded by a page whose session has since expired) get a 401: redirecting those
/// would start a login per image, each replacing the previous one's cookie.
pub async fn require_login(
    State(state): State<Arc<AppState>>,
    headers: HeaderMap,
    mut request: Request,
    next: Next,
) -> Response {
    if let Some(user) = state.auth.session_user(&state.auth.jar(&headers)) {
        request.extensions_mut().insert(user);
        return next.run(request).await;
    }

    let path = request.uri().path();
    if path.starts_with("/photos/") || path.starts_with("/thumbnails/") {
        return StatusCode::UNAUTHORIZED.into_response();
    }
    let return_to = request
        .uri()
        .path_and_query()
        .map_or("/", |p| p.as_str());
    let query: String = url_encode(return_to);
    Redirect::to(&format!("{}/auth/login?return_to={query}", state.auth.public_url))
        .into_response()
}

#[derive(Deserialize)]
pub struct LoginQuery {
    return_to: Option<String>,
}

/// `GET /auth/login?return_to=<path>`: sends the browser to Authelia.
pub async fn login(
    State(state): State<Arc<AppState>>,
    headers: HeaderMap,
    Query(query): Query<LoginQuery>,
) -> Result<impl IntoResponse, AppError> {
    let client = state.auth.client().await?;
    let (pkce_challenge, pkce_verifier) = PkceCodeChallenge::new_random_sha256();
    let (auth_url, csrf_state, nonce) = client
        .authorize_url(
            CoreAuthenticationFlow::AuthorizationCode,
            CsrfToken::new_random,
            Nonce::new_random,
        )
        .add_scope(Scope::new("profile".to_string()))
        .set_pkce_challenge(pkce_challenge)
        .url();

    let pending = PendingLogin {
        state: csrf_state.secret().clone(),
        nonce: nonce.secret().clone(),
        pkce_verifier: pkce_verifier.secret().clone(),
        return_to: safe_return_to(query.return_to.as_deref()).to_string(),
    };
    let mut cookie = state.auth.cookie(
        LOGIN_COOKIE,
        serde_json::to_string(&pending).expect("serializable"),
        "/auth",
    );
    cookie.set_max_age(Some(LOGIN_TTL.try_into().expect("fits")));

    let jar = state.auth.jar(&headers).add(cookie);
    Ok((jar, Redirect::to(auth_url.as_str())))
}

#[derive(Deserialize)]
pub struct CallbackQuery {
    code: Option<String>,
    state: Option<String>,
    error: Option<String>,
    error_description: Option<String>,
}

/// `GET /auth/callback`: Authelia's redirect back, with a code to exchange for an ID token.
pub async fn callback(
    State(state): State<Arc<AppState>>,
    headers: HeaderMap,
    Query(query): Query<CallbackQuery>,
) -> Result<Response, AppError> {
    let auth = &state.auth;
    let jar = auth.jar(&headers);

    if let Some(error) = query.error {
        // e.g. access_denied for a user who isn't in the timelapse group.
        let description = query.error_description.unwrap_or_default();
        warn!("login refused by Authelia: {error}: {description}");
        return Ok(login_failed(
            StatusCode::FORBIDDEN,
            &format!("The login server refused the login: {description} ({error})."),
            &format!("{}/logout", auth.issuer.as_str().trim_end_matches('/')),
            "Log in as someone else",
        ));
    }

    let pending = jar
        .get(LOGIN_COOKIE)
        .and_then(|cookie| serde_json::from_str::<PendingLogin>(cookie.value()).ok())
        .filter(|pending| query.state.as_ref() == Some(&pending.state));
    // No cookie: the login expired, or one started in another tab replaced it.
    let (Some(pending), Some(code)) = (pending, query.code) else {
        return Ok(login_failed(
            StatusCode::BAD_REQUEST,
            "This login expired or was started in another tab.",
            "/auth/login",
            "Try again",
        ));
    };

    let client = auth.client().await?;
    let token_response = client
        .exchange_code(AuthorizationCode::new(code))
        .map_err(|err| bad_gateway("no token endpoint", err))?
        .set_pkce_verifier(PkceCodeVerifier::new(pending.pkce_verifier))
        .request_async(&auth.http)
        .await
        .map_err(|err| bad_gateway("code exchange failed", err))?;
    let id_token = token_response
        .id_token()
        .ok_or_else(|| bad_gateway("no ID token in the token response", ""))?;
    // Checks the signature, issuer, audience, expiry and that the nonce is ours.
    let claims = id_token
        .claims(&client.id_token_verifier(), &Nonce::new(pending.nonce))
        .map_err(|err| bad_gateway("invalid ID token", err))?;

    let user = claims
        .preferred_username()
        .map(|name| name.as_str().to_string())
        .unwrap_or_else(|| claims.subject().as_str().to_string());
    info!("{user} logged in");

    let session = Session {
        user,
        expires: Utc::now().timestamp() + SESSION_TTL.as_secs() as i64,
    };
    let mut cookie = auth.cookie(
        SESSION_COOKIE,
        serde_json::to_string(&session).expect("serializable"),
        "/",
    );
    cookie.set_max_age(Some(SESSION_TTL.try_into().expect("fits")));
    let jar = jar
        .remove(Cookie::build(LOGIN_COOKIE).path("/auth"))
        .add(cookie);
    Ok((jar, Redirect::to(&pending.return_to)).into_response())
}

/// `POST /auth/logout`: ends the session here and in Authelia, whose session would
/// otherwise log the user straight back in.
pub async fn logout(State(state): State<Arc<AppState>>, headers: HeaderMap) -> impl IntoResponse {
    let jar = state
        .auth
        .jar(&headers)
        .remove(Cookie::build(SESSION_COOKIE).path("/"));
    let authelia_logout = format!("{}/logout", state.auth.issuer.as_str().trim_end_matches('/'));
    (jar, Redirect::to(&authelia_logout))
}

fn login_failed(status: StatusCode, message: &str, link: &str, link_label: &str) -> Response {
    (status, viewer::render_message("Can't log in", message, link, link_label)).into_response()
}

fn bad_gateway(context: &str, err: impl std::fmt::Display) -> AppError {
    warn!("login failed: {context}: {err}");
    AppError::new(StatusCode::BAD_GATEWAY, "login failed, try again")
}

/// Only paths on this server, so the login can't be used to redirect somewhere else.
/// `//host` and `/\host` are other sites to a browser.
fn safe_return_to(return_to: Option<&str>) -> &str {
    match return_to {
        Some(path)
            if path.starts_with('/')
                && !path.starts_with("//")
                && !path.starts_with("/\\")
                && path.parse::<Uri>().is_ok() =>
        {
            path
        }
        _ => "/",
    }
}

fn url_encode(value: &str) -> String {
    openidconnect::url::form_urlencoded::byte_serialize(value.as_bytes()).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn return_to_only_allows_local_paths() {
        assert_eq!(safe_return_to(Some("/cameras/cam?x=1")), "/cameras/cam?x=1");
        assert_eq!(safe_return_to(None), "/");
        assert_eq!(safe_return_to(Some("https://evil.example")), "/");
        assert_eq!(safe_return_to(Some("//evil.example")), "/");
        assert_eq!(safe_return_to(Some("/\\evil.example")), "/");
        assert_eq!(safe_return_to(Some("")), "/");
    }

    #[test]
    fn return_to_survives_url_encoding() {
        let encoded = url_encode("/cameras/cam/2026/10/31?a=1&b=2");
        assert_eq!(encoded, "%2Fcameras%2Fcam%2F2026%2F10%2F31%3Fa%3D1%26b%3D2");
    }
}
