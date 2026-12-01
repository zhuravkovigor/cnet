use axum::body::Bytes;
use axum::extract::DefaultBodyLimit;
use axum::http::header::CONTENT_TYPE;
use axum::routing::{get, post};
use axum::{Json, Router};
use serde::Serialize;
use tokio::net::TcpListener;

#[derive(Serialize)]
struct Greeting {
    message: &'static str,
    id: u32,
}

async fn hello() -> &'static str {
    "Hello, CNet!\n"
}

async fn json() -> Json<Greeting> {
    Json(Greeting {
        message: "Hello, CNet!",
        id: 23,
    })
}

async fn echo(body: Bytes) -> ([(axum::http::HeaderName, &'static str); 1], Bytes) {
    ([(CONTENT_TYPE, "application/octet-stream")], body)
}

#[tokio::main(flavor = "current_thread")]
async fn main() -> std::io::Result<()> {
    let listener = TcpListener::bind(("127.0.0.1", 0)).await?;
    let router = Router::new()
        .route("/hello", get(hello))
        .route("/json", get(json))
        .route("/echo", post(echo))
        .layer(DefaultBodyLimit::max(8192));
    println!("{}", listener.local_addr()?.port());
    axum::serve(listener, router).await
}
