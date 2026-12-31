// SPDX-License-Identifier: GPL-3.0-or-later
// A mod's file from the player's phone; see phone_file.h.
#include "phone_file.h"

#include <unistd.h>

#include <algorithm>
#include <cctype>

#include "../app_name.h"
#include "pe/core/strings.hpp"

namespace Eden {
namespace {

using pe::fill;
using pe::tr;

std::string Escaped(const std::string& text) {
    std::string out;
    for (const char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}
std::string Said(const char* english) { return Escaped(tr(english)); }

bool AtHome(std::uint32_t from) {
    return from >> 24 == 10 || from >> 24 == 127 || from >> 20 == 0xAC1 || from >> 16 == 0xC0A8 || from >> 16 == 0xA9FE;
}

PageReply Plain(int code, const char* reason, std::string body) {
    return {code, reason, "text/plain; charset=utf-8", std::move(body)};
}
PageReply NotFound() { return Plain(404, "Not Found", "Not found."); }

std::string Size(std::uint64_t bytes) {
    return bytes < (1u << 20) ? std::to_string((bytes + 1023) >> 10) + " KB" : std::to_string((bytes + (1u << 20) - 1) >> 20) + " MB";
}

bool Archive(const std::string& name) {
    const std::size_t dot = name.find_last_of('.');
    std::string end = dot == std::string::npos ? std::string{} : name.substr(dot);
    for (char& c : end) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return end == ".zip" || end == ".7z" || end == ".rar";
}

bool Digits(const std::string& text, std::size_t most) {
    return !text.empty() && text.size() <= most && text.find_first_not_of("0123456789") == std::string::npos;
}

constexpr const char* kStyle = R"(
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;background:#131316;
color:#f2f2f5;font:17px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
main{width:min(92vw,520px);background:#1c1c21;border-radius:20px;padding:26px;box-sizing:border-box;margin:16px 0}
h1{font-size:1.35em;margin:0 0 4px}p{margin:8px 0;color:#c9ccd6}.bad{color:#ff9d9d}
section{margin-top:22px}h2{font-size:1em;margin:0}
a,label{display:block;box-sizing:border-box;margin:10px 0 0;padding:16px;border-radius:14px;background:#e9e9ec;color:#16161a;
font-weight:600;text-align:center;text-decoration:none;cursor:pointer}
label{background:#33333a;color:#f2f2f5}.came label{background:#e9e9ec;color:#16161a}input{display:none}.busy label{opacity:.4}
progress{width:100%;height:10px;margin-top:16px;display:none}.busy progress{display:block}
)";

} // namespace

bool PhoneFile::Open(Want want, const std::string& helper, int loader_port) {
    Close();
    {
        const std::lock_guard lock(lock_);
        want_ = std::move(want);
        token_ = PictureUpload::Token();
        key_ = PictureUpload::Token();
        id_.clear();
        phone_ = next_ = 0;
        received_ = 0;
        total_ = want_.size;
        done_ = false;
        problem_.clear();
    }
    server_.SetHelper(helper, loader_port);
    if (server_.StartSite(this))
        for (int tenth = 0; tenth < 150 && server_.Get().state == PictureUpload::State::waiting; ++tenth) {
            if (!Base().empty()) return true;
            (void)::usleep(100000);
        }
    Close();
    return false;
}

void PhoneFile::Close() {
    server_.Stop();
    const std::lock_guard lock(lock_);
    if (out_) (void)std::fclose(out_);
    out_ = nullptr;
    parts_.reset();
    token_.clear();
    WipeText(key_);
}

std::string PhoneFile::Base() const {
    const PictureUpload::Status status = server_.Get();
    return status.state == PictureUpload::State::waiting ? status.url : std::string{};
}

PhoneFile::Status PhoneFile::Get() const {
    const PictureUpload::Status server = server_.Get();
    const std::lock_guard lock(lock_);
    Status status;
    if (server.state == PictureUpload::State::waiting && !server.url.empty() && !token_.empty())
        status.url = server.url + "/" + token_ + "#" + key_;
    status.received = received_;
    status.total = total_;
    status.done = done_;
    status.problem = problem_;
    if (!done_ && problem_.empty() && server.state == PictureUpload::State::failed)
        status.problem = tr("The page for your phone closed. Please try again.");
    return status;
}

PageReply PhoneFile::Answer(const PageRequest& request) {
    const std::string base = Base();
    const std::string own = base.size() > 7 ? base.substr(7) : std::string{}; // "<console>:<port>"
    // Another name for this address would be another site's page, led here.
    if (own.empty() || !AtHome(request.from) || request.host != own) return Plain(403, "Forbidden", "Forbidden.");
    if (request.path.size() < 33) return NotFound();
    const std::string rest = request.path.substr(33);
    const std::lock_guard lock(lock_);
    if (token_.empty() || request.path.substr(1, 32) != token_) return NotFound();
    if (phone_ != 0 && phone_ != request.from)
        return Plain(403, "Forbidden", tr("Another device uses this page. Start the download on the TV again for a new code."));
    if (request.method == "GET" && rest.empty()) {
        phone_ = request.from;
        return {200, "OK", "text/html; charset=utf-8", Page()};
    }
    if (request.method == "GET" && rest == "/here") return Plain(200, "OK", "yes"); // (keeps the page open)
    if (request.method != "POST") return NotFound();
    if (request.origin != base) return Plain(403, "Forbidden", "Forbidden.");
    if (request.length > MostBytes()) return Plain(413, "Payload Too Large", "Too long.");
    if (request.body.size() != request.length) return Plain(400, "Bad Request", "Not whole.");
    if (rest == "/begin") return Begin(request.body);
    if (rest.starts_with("/part/") && Digits(rest.substr(6), 6))
        return Take(static_cast<std::uint32_t>(std::stoul(rest.substr(6))), request.body);
    return NotFound();
}

// "<id: 32 hex>\n<bytes>\n<name>", sealed.
PageReply PhoneFile::Begin(const std::string& sent) {
    std::string said;
    if (sent.size() > PhoneCipher::Sent(1024) || !PhoneCipher::Open(key_, sent, &said))
        return Plain(400, "Bad Request", tr("That didn't work. Scan the code on the TV again."));
    const std::size_t first = said.find('\n'), second = first == std::string::npos ? first : said.find('\n', first + 1);
    if (first != 32 || second == std::string::npos || !Digits(said.substr(33, second - 33), 15) || done_)
        return Plain(400, "Bad Request", tr("That didn't work. Scan the code on the TV again."));
    const std::string id = said.substr(0, 32), name = said.substr(second + 1);
    const std::uint64_t size = std::stoull(said.substr(33, second - 33));
    const auto refused = [](std::string why) { return Plain(422, "Unprocessable Entity", std::move(why)); };
    if (id == id_) return refused(tr("Please try again."));
    if (!Archive(name)) return refused(tr("Send the file as it was downloaded: a .zip, .7z or .rar file."));
    if (want_.size != 0 && size != want_.size)
        return refused(want_.file.empty() ? std::string{tr("This is not the file chosen on the TV.")}
                                          : fill(tr("This is not the file chosen on the TV. Choose {0} ({1})."), {want_.file, Size(want_.size)}));
    if (size == 0 || size > want_.most) return refused(tr("This file is too large."));
    if (want_.room && !want_.room(size)) return refused(tr("There is not enough free space on the PS5."));
    if (out_) (void)std::fclose(out_);
    out_ = std::fopen(want_.path.c_str(), "wb");
    if (!out_) return Plain(500, "Internal Server Error", tr("The PS5 could not save the file."));
    id_ = id;
    parts_ = std::make_unique<PhoneCipher::Parts>(key_, id);
    next_ = 0;
    received_ = 0;
    total_ = size;
    return Plain(200, "OK", "go");
}

PageReply PhoneFile::Take(std::uint32_t number, std::string sent) {
    if (parts_ && next_ != 0 && number == next_ - 1) return Plain(200, "OK", done_ ? "done" : "go"); // (its answer was lost)
    if (!parts_ || !out_ || done_ || number != next_) return Plain(409, "Conflict", tr("Please try again."));
    const std::uint64_t left = total_ - received_;
    if (!parts_->Open(number, &sent) || sent.size() != std::min<std::uint64_t>(left, kPart))
        return Plain(400, "Bad Request", tr("Part of the file got lost on the way."));
    if (std::fwrite(sent.data(), 1, sent.size(), out_) != sent.size()) {
        problem_ = tr("Not enough free space, or the drive could not be written to.");
        return Plain(500, "Internal Server Error", tr("The PS5 could not save the file."));
    }
    received_ += sent.size();
    ++next_;
    if (received_ < total_) return Plain(200, "OK", "go");
    const bool kept = std::fclose(out_) == 0;
    out_ = nullptr;
    if (!kept) {
        problem_ = tr("Not enough free space, or the drive could not be written to.");
        return Plain(500, "Internal Server Error", tr("The PS5 could not save the file."));
    }
    done_ = true;
    return Plain(200, "OK", "done");
}

// Archives only: a phone that is asked for any file offers its photos and its camera first. The last one is what some
// phones call a .7z or .rar they do not know.
constexpr const char* kArchives = ".zip,.7z,.rar,application/zip,application/x-zip-compressed,application/x-7z-compressed,"
                                  "application/vnd.rar,application/x-rar-compressed,application/octet-stream";

// The words a script says stand in the page as they are (data-...), so none is ever read as script.
std::string PhoneFile::Page() const {
    const std::string file = want_.file.empty() ? std::string{} : "<p>" + Escaped(want_.file + "  \xC2\xB7  " + Size(want_.size)) + "</p>";
    return std::string{R"(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>)"} +
           EDEN_APP_NAME + "</title><style>" + kStyle + "</style></head><body><main><h1>" + Escaped(want_.mod) + "</h1>" + file +
           "<section><h2>1. " + Escaped(fill(tr("Download it from {0}"), {want_.site})) + "</h2><p>" +
           Said(TR("Sign in there if it asks. A free account is enough.")) + "</p><a id=\"go\" target=\"_blank\" rel=\"noreferrer noopener\" href=\"" +
           Escaped(want_.page) + "\">" + Escaped(fill(tr("Open {0}"), {want_.site})) + "</a></section><section id=\"send\"><h2>2. " +
           Said(TR("Come back here and send it to the PS5")) + "</h2><label>" + Said(TR("Choose the downloaded file")) +
           "<input id=\"file\" type=\"file\" accept=\"" + kArchives + "\"></label><progress id=\"bar\" max=\"1\" value=\"0\"></progress><p id=\"state\" data-sending=\"" +
           Said(TR("Sending. Keep this page open.")) + "\" data-done=\"" + Said(TR("Sent. Now look at the TV to finish "
                                                                                   "installing. You can close this page.")) +
           "\" data-again=\"" + Said(TR("The connection broke off. Trying again.")) + "\" data-gone=\"" +
           Said(TR("The PS5 does not answer. Start the download on the TV again.")) + "\" data-scan=\"" +
           Said(TR("Scan the code on the TV. Typing the address is not enough.")) + "\" data-read=\"" +
           Said(TR("Your phone could not read this file. Choose it again.")) + R"("></p></section></main><script>)" + PhoneCipher::kScript +
           PhoneCipher::kPartScript + "const size=" + std::to_string(kPart) + R"(,key=location.hash.slice(1),box=document.getElementById('send'),
 state=document.getElementById('state'),bar=document.getElementById('bar'),pick=document.getElementById('file');
const say=(t,bad)=>{state.textContent=t;state.className=bad?'bad':'';},word=(k,bad)=>say(state.dataset[k],bad);
const wait=t=>new Promise(r=>setTimeout(r,t));
let busy=false,done=false;
if(!/^[0-9a-f]{32}$/.test(key))word('scan',true);
document.getElementById('go').addEventListener('click',()=>box.classList.add('came'));
setInterval(()=>{if(!busy&&!done)fetch(location.pathname+'/here',{cache:'no-store'}).catch(()=>{});},60000);
// One request; a connection that broke off is tried again for a while.
const post=async(to,body)=>{for(let n=0;;n++){
 try{const r=await fetch(location.pathname+to,{method:'POST',headers:{'Content-Type':'application/octet-stream'},body}),t=await r.text();
  if(!r.ok)throw{told:t};if(n)word('sending');return t;}
 catch(x){if(x.told)throw x;if(n===8)throw{told:state.dataset.gone};word('again');await wait(500*(n+1));}}};
pick.addEventListener('change',async()=>{
 const f=pick.files[0];pick.value='';
 if(!f||busy||done)return;
 if(!/^[0-9a-f]{32}$/.test(key))return word('scan',true);
 busy=true;box.classList.add('busy');bar.value=0;word('sending');
 try{
  const id=hex(crypto.getRandomValues(new Uint8Array(16))),keys=partKeys(key,id);
  await post('/begin',seal(key,id+'\n'+f.size+'\n'+f.name));
  // The next part is made ready while one is on its way.
  const make=async n=>{const at=n*size,long=Math.min(size,f.size-at);if(long<=0)return null;
   let data;try{data=await f.slice(at,at+long).arrayBuffer();}catch(x){throw{told:state.dataset.read};}
   const room=new ArrayBuffer(72+long+192);new Uint8Array(room).set(new Uint8Array(data),72);return part(room,long,keys,n);};
  let next=make(0);
  for(let n=0;;n++){const now=await next;if(!now)break;next=make(n+1);next.catch(()=>{});
   await post('/part/'+n,now);bar.value=Math.min(1,(n+1)*size/f.size);}
  done=true;word('done');
 }catch(x){say(x.told||state.dataset.gone,true);}
 busy=false;box.classList.remove('busy');
});
</script></body></html>)";
}

} // namespace Eden
