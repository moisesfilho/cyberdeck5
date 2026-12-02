#include "apps/portal/cyberdeck_portal_http.h"

#include "apps/portal/cyberdeck_portal_fat.h"
#include "apps/portal/cyberdeck_portal_policy.h"
#include "platform/net/cyberdeck_local_peer.h"

#include "esp_http_server.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cyberdeck_portal::http {
namespace {

constexpr std::size_t k_buffer_size = 4096;
constexpr std::size_t k_page_size = 32;
constexpr rate_limit_policy k_login_limit{5, 60'000'000, 60'000'000};

constexpr char k_page[] = R"PORTAL(<!doctype html>
<html lang="pt-BR"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Tab5 · Cartão SD</title>
<style>
:root{--bg:#0b0b0b;--panel:#121212;--bar:#171717;--field:#1c1c1c;--line:#3a3a3a;--text:#e8e8e8;
  --muted:#9a9a9a;--accent:#8ad7c0;--mono:ui-monospace,SFMono-Regular,Menlo,Consolas,"DejaVu Sans Mono","Liberation Mono",monospace}
*{box-sizing:border-box}
[hidden]{display:none!important}
html{-webkit-text-size-adjust:100%}
body{margin:0;padding:clamp(.75rem,2vw,1.75rem);background:var(--bg);color:var(--text);
  font:15px/1.55 var(--mono)}
.screen{display:flex;flex-direction:column;gap:clamp(.75rem,1.5vw,1.25rem);
  width:100%;max-width:90rem;margin:0 auto}
.titlebar{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;
  gap:.35rem .75rem;padding:.55rem .85rem;background:var(--bar);border:1px solid var(--line);
  border-radius:.3rem;font-size:.8rem;letter-spacing:.08em;text-transform:uppercase;color:var(--muted)}
.titlebar .brand{color:var(--accent)}
.panel{background:var(--panel);border:1px solid var(--line);border-radius:.3rem;
  padding:clamp(.85rem,2vw,1.25rem)}
h1{margin:0;font-size:1.1rem;letter-spacing:.08em;text-transform:uppercase}
.hint{margin:.6rem 0 1.1rem;color:var(--muted);max-width:72ch}
.controls,.toolbar{display:flex;flex-wrap:wrap;align-items:center;gap:.5rem .75rem;min-width:0}
.actions{display:flex;flex-wrap:wrap;gap:1rem 2rem;align-items:flex-end;
  border-top:1px dashed var(--line);padding-top:1rem}
.action{display:flex;flex-wrap:nowrap;align-items:flex-end;gap:.6rem;min-width:0;flex:1 1 18rem;max-width:34rem}
label{display:inline-flex;flex-wrap:wrap;align-items:center;gap:.5rem;min-width:0;max-width:100%}
.action label{flex-direction:column;align-items:stretch;gap:.3rem;flex:1 1 auto;color:var(--muted)}
input,button{font:inherit;color:var(--text);background:var(--field);border:1px solid var(--line);
  border-radius:.25rem;padding:.45em .7em}
input{min-width:0;max-width:100%}
#code{width:8rem}
button{cursor:pointer;background:#222}
button:hover{background:#2c2c2c;border-color:#5f5f5f}
button:active{transform:translateY(1px)}
:focus-visible{outline:2px solid var(--accent);outline-offset:2px}
#message{margin:.9rem 0 0;padding-left:.7rem;border-left:2px solid var(--accent);overflow-wrap:anywhere}
#message:empty{margin:0;padding:0;border:0}
#main{display:flex;flex-direction:column;gap:1rem}
#path{color:var(--accent);font-weight:600;min-width:0;overflow-wrap:anywhere}
#items{list-style:none;margin:0;padding:0;display:grid;gap:.4rem;align-items:start;
  grid-template-columns:repeat(auto-fill,minmax(min(100%,22rem),1fr))}
#items li{display:flex;flex-wrap:wrap;align-items:baseline;gap:.15rem .6rem;min-width:0;
  padding:.45rem .6rem;background:#0f0f0f;border:1px solid #2c2c2c;border-radius:.25rem}
#items button{flex:1 1 10rem;min-width:0;text-align:left;background:transparent;border:0;padding:.1rem 0;
  overflow-wrap:anywhere;word-break:break-word}
#items button:hover{background:transparent;color:var(--accent);text-decoration:underline}
@media (min-width:60rem){h1{font-size:1.3rem}#items{gap:.5rem}}
@media (max-width:30rem){.titlebar{font-size:.72rem}.panel{padding:.85rem 1rem}}
</style></head>
<body>
<div class="screen">
<header class="titlebar"><span class="brand">tab5://portal</span><span>cartão sd</span></header>
<div class="panel">
<h1>Cartão SD</h1>
<p class="hint">Digite o código exibido no Tab5. Disponível apenas enquanto a tela do portal estiver aberta.</p>
<div class="controls"><label>Código <input id="code" maxlength="6" autocomplete="off"></label><button id="open">Abrir</button></div>
<p id="message" role="status"></p>
<main id="main" hidden>
<div class="toolbar"><button id="up">Subir</button><strong id="path"></strong></div>
<ul id="items"></ul>
<div class="actions">
<div class="action"><label>Enviar arquivo <input id="file" type="file"></label><button id="send">Salvar no SD</button></div>
<div class="action"><label>Nova pasta <input id="folder" maxlength="64" autocomplete="off"></label><button id="mk">Criar pasta</button></div>
</div>
</main>
</div>
</div>
<script>
const $=id=>document.getElementById(id);
let dir='/', csrf='';
function pathHeader(path){return btoa(String.fromCharCode(...new TextEncoder().encode(path)))}
async function request(url,options={}){
  const response=await fetch(url,{cache:'no-store',...options});
  if(!response.ok)throw Error((await response.text())||`HTTP ${response.status}`);
  return response;
}
function child(name){return (dir==='/'?'/' : dir+'/')+name}
async function listing(){
  $('path').textContent=dir;
  $('items').replaceChildren();
  let after='';
  do {
    const opts={'X-Portal-Path':pathHeader(dir)};
    if(after)opts['X-Portal-After']=pathHeader(after);
    const page=await (await request('/portal/list',{headers:opts})).json();
    for(const entry of page.entries){
      const item=document.createElement('li'), button=document.createElement('button');
      button.textContent=(entry.directory?'📁 ':'⬇ ')+entry.name;
      button.onclick=async()=>{
        if(entry.directory){dir=child(entry.name);await display(listing)}
        else {
          const form=document.createElement('form'), path=document.createElement('input');
          form.method='POST';form.action='/portal/download';path.type='hidden';
          path.name='path';path.value=child(entry.name);
          form.append(path);document.body.append(form);form.submit();form.remove();
        }
      };
      item.append(button,document.createTextNode(entry.directory?'':` ${entry.size} bytes`));
      $('items').append(item);
    }
    after=page.next||'';
  }while(after);
}
async function display(action){try{$('message').textContent='';await action()}catch(error){$('message').textContent=error.message}}
$('open').onclick=()=>display(async()=>{
  const code=$('code').value.trim();
  if(!/^[A-Za-z0-9]{6}$/.test(code))throw Error('Código inválido');
  const login=await fetch('/portal/login',{method:'POST',body:code,cache:'no-store'});
  if(!login.ok)throw Error(`Acesso recusado (${login.status})`);
  csrf=(await login.json()).csrf;
  await listing();$('code').value='';$('main').hidden=false;
});
$('up').onclick=()=>display(async()=>{dir=dir.slice(0,dir.lastIndexOf('/'))||'/';await listing()});
$('mk').onclick=()=>display(async()=>{
  const name=$('folder').value.trim();
  if(!name||name==='.'||name==='..'||/[\/\\]/.test(name))throw Error('Nome inválido');
  await request('/portal/mkdir',{method:'POST',headers:{'X-Portal-Path':pathHeader(child(name)),
    'X-Portal-CSRF':csrf}});
  $('folder').value='';await listing();
});
// Incremental SHA-256. Never buffers the file for hashing (HTTP on the LAN is
// not a secure context, so window.crypto.subtle is unavailable).
const K=[0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2];
const rot=(x,n)=>(x>>>n)|(x<<(32-n));
class Hash {
  constructor(){
    this.h=new Uint32Array([0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
      0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19]);
    this.block=new Uint8Array(64);this.used=0;this.count=0;
  }
  compress(){
    const w=new Uint32Array(64), b=this.block;
    for(let i=0;i<16;i++)w[i]=((b[i*4]<<24)|(b[i*4+1]<<16)|(b[i*4+2]<<8)|b[i*4+3])>>>0;
    for(let i=16;i<64;i++)w[i]=(w[i-16]+(rot(w[i-15],7)^rot(w[i-15],18)^(w[i-15]>>>3))
      +w[i-7]+(rot(w[i-2],17)^rot(w[i-2],19)^(w[i-2]>>>10)))>>>0;
    let [a,c,d,e,f,g,h,j]=this.h;
    for(let i=0;i<64;i++){
      const t1=(j+(rot(f,6)^rot(f,11)^rot(f,25))+((f&g)^(~f&h))+K[i]+w[i])>>>0;
      const t2=((rot(a,2)^rot(a,13)^rot(a,22))+((a&c)^(a&d)^(c&d)))>>>0;
      j=h;h=g;g=f;f=(e+t1)>>>0;e=d;d=c;c=a;a=(t1+t2)>>>0;
    }
    const next=[a,c,d,e,f,g,h,j];
    for(let i=0;i<8;i++)this.h[i]=(this.h[i]+next[i])>>>0;
  }
  update(bytes){
    this.count+=bytes.length;
    for(let i=0;i<bytes.length;){
      const size=Math.min(bytes.length-i,64-this.used);
      this.block.set(bytes.subarray(i,i+size),this.used);i+=size;this.used+=size;
      if(this.used===64){this.compress();this.used=0}
    }
  }
  digest(){
    const bits=BigInt(this.count)*8n;
    this.block[this.used++]=0x80;
    if(this.used>56){this.block.fill(0,this.used);this.compress();this.used=0}
    this.block.fill(0,this.used,56);
    for(let i=0;i<8;i++)this.block[63-i]=Number((bits>>BigInt(8*i))&255n);
    this.compress();
    return [...this.h].map(n=>n.toString(16).padStart(8,'0')).join('');
  }
}
$('send').onclick=()=>display(async()=>{
  const file=$('file').files[0];
  if(!file)throw Error('Selecione um arquivo');
  if(file.size>0xffffffff)throw Error('Arquivo maior que o limite FAT32');
  const hash=new Hash();
  for(let offset=0;offset<file.size;offset+=65536)
    hash.update(new Uint8Array(await file.slice(offset,offset+65536).arrayBuffer()));
  const response=await request('/portal/upload',{method:'POST',body:file,
    headers:{'X-Portal-Path':pathHeader(child(file.name)),'X-Portal-SHA256':hash.digest(),
      'X-Portal-CSRF':csrf}});
  $('message').textContent=await response.text();
  await listing();
});
</script></html>)PORTAL";

std::mutex s_lifecycle_mutex;
httpd_handle_t s_server = nullptr;
cyberdeck_sd_io::portal_grant s_grant;
stored_credential s_credential{};
rate_limit_state s_login_failures{};
std::atomic<bool> s_stopping{false};
std::uint8_t s_session[16]{};
std::uint8_t s_csrf[16]{};
std::uint64_t s_session_expires_us = 0;
bool s_session_active = false;

std::string hex(const std::uint8_t *bytes, std::size_t length) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(length * 2, '\0');
    for (std::size_t i = 0; i < length; ++i) {
        result[2 * i] = digits[bytes[i] >> 4];
        result[2 * i + 1] = digits[bytes[i] & 15];
    }
    return result;
}

bool equal_constant(std::string_view first, std::string_view second) {
    if (first.size() != second.size())
        return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < first.size(); ++i)
        difference |= static_cast<unsigned char>(first[i]) ^ static_cast<unsigned char>(second[i]);
    return difference == 0;
}

bool random_bytes(std::uint8_t *out, std::size_t size, void *) {
    if (out == nullptr || size == 0)
        return false;
    esp_fill_random(out, size);
    return true;
}

bool derive(const std::uint8_t *salt, std::size_t salt_size, const char *password, std::size_t password_size,
            std::uint8_t *out, std::size_t out_size, void *) {
    if (salt == nullptr || password == nullptr || out == nullptr || out_size != 32)
        return false;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == nullptr)
        return false;
    mbedtls_md_context_t md;
    mbedtls_md_init(&md);
    const bool ok = mbedtls_md_setup(&md, info, 0) == 0 && mbedtls_md_starts(&md) == 0 &&
                    mbedtls_md_update(&md, salt, salt_size) == 0 &&
                    mbedtls_md_update(&md, reinterpret_cast<const unsigned char *>(password), password_size) == 0 &&
                    mbedtls_md_finish(&md, out) == 0;
    mbedtls_md_free(&md);
    return ok;
}

void reply(httpd_req_t *request, const char *status, const char *text) {
    httpd_resp_set_status(request, status);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    (void)httpd_resp_sendstr(request, text);
}

bool header(httpd_req_t *request, const char *key, std::size_t maximum, std::string &out) {
    const std::size_t length = httpd_req_get_hdr_value_len(request, key);
    if (length == 0 || length > maximum)
        return false;
    std::unique_ptr<char[]> storage(new (std::nothrow) char[length + 1]);
    if (!storage || httpd_req_get_hdr_value_str(request, key, storage.get(), length + 1) != ESP_OK)
        return false;
    out.assign(storage.get(), length);
    return true;
}

bool path_header(httpd_req_t *request, const char *key, std::string &out) {
    std::string encoded;
    if (!header(request, key, 768, encoded))
        return false;
    unsigned char decoded[385]{};
    std::size_t written = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded), &written,
                              reinterpret_cast<const unsigned char *>(encoded.data()), encoded.size()) != 0 ||
        written == 0 || written > 384)
        return false;
    out.assign(reinterpret_cast<const char *>(decoded), written);
    return true;
}

bool decode_form_value(std::string_view encoded, std::string &out) {
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] != '%') {
            out.push_back(encoded[i] == '+' ? ' ' : encoded[i]);
            continue;
        }
        const auto digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        if (i + 2 >= encoded.size() || digit(encoded[i + 1]) < 0 || digit(encoded[i + 2]) < 0)
            return false;
        out.push_back(static_cast<char>((digit(encoded[i + 1]) << 4) | digit(encoded[i + 2])));
        i += 2;
        if (out.size() > 384)
            return false;
    }
    return !out.empty() && out.size() <= 384;
}

bool local_and_live(httpd_req_t *request) {
    if (!cyberdeck_net::socket_is_local_peer(httpd_req_to_sockfd(request))) {
        reply(request, "403 Forbidden", "LAN only");
        return false;
    }
    if (s_stopping || !cyberdeck_sd_io::portal_grant_authorized(s_grant)) {
        reply(request, "503 Service Unavailable", "Portal closed");
        return false;
    }
    return true;
}

esp_err_t page(httpd_req_t *request) {
    if (!local_and_live(request))
        return ESP_OK;
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Content-Security-Policy",
                       "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
                       "connect-src 'self'; form-action 'self'; img-src 'self' blob:");
    return httpd_resp_send(request, k_page, HTTPD_RESP_USE_STRLEN);
}

bool authorized(httpd_req_t *request) {
    if (!local_and_live(request))
        return false;
    std::string cookies;
    if (!s_session_active || static_cast<std::uint64_t>(esp_timer_get_time()) >= s_session_expires_us ||
        !header(request, "Cookie", 512, cookies)) {
        reply(request, "401 Unauthorized", "Login required");
        return false;
    }
    const auto start = cookies.find("portal=");
    if (start == std::string::npos || (start != 0 && cookies[start - 1] != ' ' && cookies[start - 1] != ';')) {
        reply(request, "401 Unauthorized", "Login required");
        return false;
    }
    const std::string_view token(cookies.data() + start + 7, cookies.size() - start - 7);
    if (token.size() < 32 || !equal_constant(token.substr(0, 32), hex(s_session, sizeof(s_session))) ||
        (token.size() != 32 && token[32] != ';')) {
        reply(request, "401 Unauthorized", "Login required");
        return false;
    }
    return true;
}

esp_err_t login(httpd_req_t *request) {
    if (!local_and_live(request))
        return ESP_OK;
    const std::uint64_t now = static_cast<std::uint64_t>(esp_timer_get_time());
    if (rate_limited(s_login_failures, now, k_login_limit)) {
        reply(request, "429 Too Many Requests", "Try later");
        return ESP_OK;
    }
    if (request->content_len != k_password_length) {
        reply(request, "400 Bad Request", "Invalid code length");
        return ESP_OK;
    }
    char code[k_password_length + 1]{};
    std::size_t received = 0;
    while (received < k_password_length) {
        const int size = httpd_req_recv(request, code + received, k_password_length - received);
        if (size <= 0) {
            reply(request, "400 Bad Request", "Incomplete code");
            return ESP_OK;
        }
        received += static_cast<std::size_t>(size);
    }
    const bool valid = verify_credential(s_credential, code, received, derive, nullptr);
    std::memset(code, 0, sizeof(code));
    if (!valid) {
        record_auth_failure(s_login_failures, now, k_login_limit);
        reply(request, "401 Unauthorized", "Invalid code");
        return ESP_OK;
    }
    random_bytes(s_session, sizeof(s_session), nullptr);
    random_bytes(s_csrf, sizeof(s_csrf), nullptr);
    s_session_expires_us = now + 30ULL * 60ULL * 1'000'000ULL;
    s_session_active = true;
    const std::string cookie = "portal=" + hex(s_session, sizeof(s_session)) +
                               "; HttpOnly; SameSite=Strict; Path=/portal";
    const std::string result = "{\"csrf\":\"" + hex(s_csrf, sizeof(s_csrf)) + "\"}";
    httpd_resp_set_hdr(request, "Set-Cookie", cookie.c_str());
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_send(request, result.data(), result.size());
}

void json_string(std::string &body, std::string_view text) {
    constexpr char digits[] = "0123456789abcdef";
    body.push_back('"');
    for (unsigned char byte : text) {
        if (byte == '"' || byte == '\\') {
            body.push_back('\\');
            body.push_back(static_cast<char>(byte));
        } else if (byte < 0x20) {
            body += "\\u00";
            body.push_back(digits[byte >> 4]);
            body.push_back(digits[byte & 15]);
        } else {
            body.push_back(static_cast<char>(byte));
        }
    }
    body.push_back('"');
}

esp_err_t list(httpd_req_t *request) {
    if (!authorized(request))
        return ESP_OK;
    std::string path;
    if (!path_header(request, "X-Portal-Path", path)) {
        reply(request, "400 Bad Request", "Path required");
        return ESP_OK;
    }
    std::string after;
    const std::size_t after_length = httpd_req_get_hdr_value_len(request, "X-Portal-After");
    if (after_length != 0 && (!path_header(request, "X-Portal-After", after) || after.size() > 255)) {
        reply(request, "400 Bad Request", "Invalid cursor");
        return ESP_OK;
    }
    std::vector<fat::entry> entries;
    bool more = false;
    const auto result = fat::list_page(s_grant, path, after, k_page_size, entries, more);
    if (result != fat::status::ok) {
        reply(request, result == fat::status::invalid_path ? "400 Bad Request" : "503 Service Unavailable",
              "Listing unavailable");
        return ESP_OK;
    }
    std::string body = "{\"entries\":[";
    for (const auto &entry : entries) {
        if (body.back() != '[')
            body.push_back(',');
        body += "{\"name\":";
        json_string(body, entry.name);
        body += ",\"directory\":";
        body += entry.kind == fs::entry_kind::directory ? "true" : "false";
        body += ",\"size\":";
        body += std::to_string(entry.size);
        body.push_back('}');
    }
    body += "],\"next\":";
    if (more && !entries.empty())
        json_string(body, entries.back().name);
    else
        body += "null";
    body.push_back('}');
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, body.data(), body.size());
}

struct download_context {
    httpd_req_t *request;
    const char *disposition;
    bool failed = false;
    bool started = false;
};

bool send_file_chunk(void *opaque, const std::uint8_t *bytes, std::size_t length) {
    auto &ctx = *static_cast<download_context *>(opaque);
    if (s_stopping) {
        ctx.failed = true;
        return false;
    }
    if (!ctx.started) {
        httpd_resp_set_type(ctx.request, "application/octet-stream");
        httpd_resp_set_hdr(ctx.request, "Cache-Control", "no-store");
        httpd_resp_set_hdr(ctx.request, "Content-Disposition", ctx.disposition);
        ctx.started = true;
    }
    if (httpd_resp_send_chunk(ctx.request, reinterpret_cast<const char *>(bytes), length) == ESP_OK)
        return true;
    ctx.failed = true;
    return false;
}

esp_err_t download(httpd_req_t *request) {
    if (!authorized(request))
        return ESP_OK;
    if (request->content_len < 6 || request->content_len > 1536) {
        reply(request, "400 Bad Request", "Invalid path");
        return ESP_OK;
    }
    std::string form(request->content_len, '\0');
    std::size_t received = 0;
    while (received < form.size()) {
        const int size = httpd_req_recv(request, form.data() + received, form.size() - received);
        if (size <= 0)
            return ESP_FAIL;
        received += static_cast<std::size_t>(size);
    }
    std::string path;
    if (form.compare(0, 5, "path=") != 0 || form.find('&', 5) != std::string::npos ||
        !decode_form_value(std::string_view(form).substr(5), path)) {
        reply(request, "400 Bad Request", "Invalid path");
        return ESP_OK;
    }
    std::unique_ptr<std::uint8_t[]> buffer(new (std::nothrow) std::uint8_t[k_buffer_size]);
    if (!buffer) {
        reply(request, "503 Service Unavailable", "No memory");
        return ESP_OK;
    }
    std::string disposition = "attachment; filename=\"download\"; filename*=UTF-8''";
    constexpr char digits[] = "0123456789ABCDEF";
    for (unsigned char byte : std::string_view(path).substr(path.find_last_of('/') + 1)) {
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.') {
            disposition.push_back(static_cast<char>(byte));
        } else {
            disposition.push_back('%');
            disposition.push_back(digits[byte >> 4]);
            disposition.push_back(digits[byte & 15]);
        }
    }
    download_context ctx{request, disposition.c_str()};
    std::uint64_t sent = 0;
    const auto result = fat::download(s_grant, path, buffer.get(), k_buffer_size, send_file_chunk, &ctx, sent);
    if (ctx.failed)
        return ESP_FAIL;
    if (result != fat::status::ok) {
        reply(request, result == fat::status::invalid_path ? "400 Bad Request" : "404 Not Found",
              "File unavailable");
        return ESP_OK;
    }
    if (!ctx.started) {
        httpd_resp_set_type(request, "application/octet-stream");
        httpd_resp_set_hdr(request, "Cache-Control", "no-store");
        httpd_resp_set_hdr(request, "Content-Disposition", disposition.c_str());
    }
    return httpd_resp_send_chunk(request, nullptr, 0);
}

struct upload_context {
    httpd_req_t *request;
    std::uint64_t remaining;
};

upload::status receive_file_chunk(void *opaque, std::uint8_t *buffer, std::size_t capacity, std::size_t *read) {
    auto &ctx = *static_cast<upload_context *>(opaque);
    *read = 0;
    if (s_stopping)
        return upload::status::source_error;
    if (ctx.remaining == 0)
        return upload::status::ok;
    const int received = httpd_req_recv(ctx.request, reinterpret_cast<char *>(buffer),
                                        std::min<std::size_t>(capacity, ctx.remaining));
    if (received <= 0)
        return upload::status::source_error;
    *read = static_cast<std::size_t>(received);
    ctx.remaining -= *read;
    return upload::status::ok;
}

esp_err_t mkdir_handler(httpd_req_t *request) {
    if (!authorized(request))
        return ESP_OK;
    std::string csrf;
    if (!header(request, "X-Portal-CSRF", 32, csrf) || !equal_constant(csrf, hex(s_csrf, sizeof(s_csrf)))) {
        reply(request, "403 Forbidden", "Invalid request token");
        return ESP_OK;
    }
    std::string path;
    if (!path_header(request, "X-Portal-Path", path) || path.size() < 2 || path.back() == '/') {
        reply(request, "400 Bad Request", "Invalid path");
        return ESP_OK;
    }
    switch (fat::create_directory(s_grant, path)) {
    case fs::status::ok:
        reply(request, "201 Created", "Directory created");
        break;
    case fs::status::already_exists:
        reply(request, "409 Conflict", "Directory already exists");
        break;
    case fs::status::not_found:
    case fs::status::not_directory:
        reply(request, "404 Not Found", "Parent directory not found");
        break;
    case fs::status::invalid_path:
        reply(request, "400 Bad Request", "Invalid path");
        break;
    default:
        reply(request, "503 Service Unavailable", "Directory not created");
        break;
    }
    return ESP_OK;
}

esp_err_t upload_file(httpd_req_t *request) {
    if (!authorized(request))
        return ESP_OK;
    std::string csrf;
    if (!header(request, "X-Portal-CSRF", 32, csrf) ||
        !equal_constant(csrf, hex(s_csrf, sizeof(s_csrf)))) {
        reply(request, "403 Forbidden", "Invalid request token");
        return ESP_OK;
    }
    std::string path;
    std::string digest;
    if (!path_header(request, "X-Portal-Path", path) ||
        !header(request, "X-Portal-SHA256", 64, digest) || path.size() < 2 ||
        path.find_last_of('/') == std::string::npos ||
        request->content_len > upload::k_max_fat_file_size) {
        reply(request, "400 Bad Request", "Invalid upload metadata");
        return ESP_OK;
    }
    const auto separator = path.find_last_of('/');
    const auto directory = std::string_view(path).substr(0, separator == 0 ? 1 : separator);
    const auto name = std::string_view(path).substr(separator + 1);
    std::unique_ptr<std::uint8_t[]> buffer(new (std::nothrow) std::uint8_t[k_buffer_size]);
    if (!buffer) {
        reply(request, "503 Service Unavailable", "No memory");
        return ESP_OK;
    }
    upload_context ctx{request, request->content_len};
    upload::outcome outcome{};
    const auto result = fat::upload(s_grant, directory, name, ctx.remaining, digest, buffer.get(), k_buffer_size,
                                    receive_file_chunk, &ctx, outcome);
    if (result == upload::status::ok && ctx.remaining == 0 && outcome.published) {
        reply(request, "201 Created", "Saved and SHA-256 verified");
    } else if (result == upload::status::already_exists) {
        reply(request, "409 Conflict", "File already exists");
    } else if (result == upload::status::digest_mismatch) {
        reply(request, "422 Unprocessable Entity", "SHA-256 mismatch");
    } else {
        reply(request, "400 Bad Request", "Upload rejected");
    }
    return ESP_OK;
}

} // namespace

esp_err_t start(cyberdeck_sd_io::portal_grant &&grant, char *code, std::size_t capacity) {
    std::lock_guard<std::mutex> lock(s_lifecycle_mutex);
    if (s_server != nullptr || s_stopping || !cyberdeck_sd_io::portal_grant_authorized(grant) ||
        code == nullptr || capacity < k_password_length + 1)
        return ESP_ERR_INVALID_STATE;
    code[0] = '\0';
    if (!generate_password(random_bytes, nullptr, code, capacity) ||
        !create_credential(code, k_password_length, random_bytes, derive, nullptr, &s_credential)) {
        std::memset(code, 0, capacity);
        return ESP_FAIL;
    }
    s_login_failures = {};
    s_session_active = false;
    std::memset(s_session, 0, sizeof(s_session));
    std::memset(s_csrf, 0, sizeof(s_csrf));
    s_grant = std::move(grant);
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8081;
    config.ctrl_port = 32769;
    config.max_uri_handlers = 6;
    config.stack_size = 8192;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    if (httpd_start(&s_server, &config) != ESP_OK) {
        s_stopping = true;
        std::memset(code, 0, capacity);
        return ESP_FAIL;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/portal", .method = HTTP_GET, .handler = page, .user_ctx = nullptr},
        {.uri = "/portal/login", .method = HTTP_POST, .handler = login, .user_ctx = nullptr},
        {.uri = "/portal/list", .method = HTTP_GET, .handler = list, .user_ctx = nullptr},
        {.uri = "/portal/download", .method = HTTP_POST, .handler = download, .user_ctx = nullptr},
        {.uri = "/portal/upload", .method = HTTP_POST, .handler = upload_file, .user_ctx = nullptr},
        {.uri = "/portal/mkdir", .method = HTTP_POST, .handler = mkdir_handler, .user_ctx = nullptr},
    };
    for (const auto &route : routes) {
        if (httpd_register_uri_handler(s_server, &route) == ESP_OK)
            continue;
        s_stopping = true;
        std::memset(code, 0, capacity);
        if (httpd_stop(s_server) == ESP_OK)
            s_server = nullptr;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t stop() {
    std::lock_guard<std::mutex> lock(s_lifecycle_mutex);
    s_stopping = true;
    if (s_server != nullptr) {
        if (httpd_stop(s_server) != ESP_OK)
            return ESP_FAIL;
        s_server = nullptr;
    }
    if (s_grant && s_grant.revoke_and_drain(std::chrono::steady_clock::now() +
                                           cyberdeck_sd_io::k_portal_grant_drain_timeout) !=
                       cyberdeck_sd_io::drain_result::drained)
        return ESP_ERR_TIMEOUT;
    if (s_grant && !s_grant.release())
        return ESP_FAIL;
    s_credential = {};
    s_login_failures = {};
    s_session_active = false;
    std::memset(s_session, 0, sizeof(s_session));
    std::memset(s_csrf, 0, sizeof(s_csrf));
    s_stopping = false;
    return ESP_OK;
}

bool active() {
    std::lock_guard<std::mutex> lock(s_lifecycle_mutex);
    return s_server != nullptr && !s_stopping;
}

} // namespace cyberdeck_portal::http
