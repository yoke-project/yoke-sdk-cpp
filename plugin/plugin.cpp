// The plugin library. One thread reads the Session and turns what arrives into events; a second beats
// and keeps the deadline of a close. gRPC allows one write at a time beside a read, so every write goes
// under one lock.
#include "yoke/plugin.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include "wire.hpp"
#include "yoke/plugin/v1/register.grpc.pb.h"
#include "yoke/plugin/v1/session.grpc.pb.h"

namespace yoke::plugin {

namespace {

using Clock = std::chrono::steady_clock;

// How long a close waits for the Core to end the stream before the departure is one anyway.
constexpr auto close_grace = std::chrono::seconds(2);

// ---- the Manifest ----

std::string yaml_quoted(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20 || c == 0x7f) {
            char escaped[5];
            std::snprintf(escaped, sizeof escaped, "\\x%02x", c);
            out += escaped;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

void ids(std::ostringstream &out, const char *key, const std::vector<std::string> &list) {
    if (list.empty()) {
        return;
    }
    out << key << ":\n";
    for (const auto &id : list) {
        out << "  - id: " << yaml_quoted(id) << "\n";
    }
}

const char *governed(Governs kind) {
    switch (kind) {
    case Governs::stream:
        return "stream";
    case Governs::command:
        return "command";
    case Governs::query:
        return "query";
    case Governs::occurrence:
        return "occurrence";
    case Governs::surface:
        return "surface";
    case Governs::use_query:
    case Governs::use_stream:
        return "use";
    }
    return "";
}

// An enumeration's value as its name says it, without its prefix: `STAGE_UNIT_CONFLICT`, `unit conflict`.
std::string spoken(std::string name, const std::string &prefix) {
    if (name.rfind(prefix, 0) == 0) {
        name = name.substr(prefix.size());
    }
    if (name.empty()) {
        return "unspecified";
    }
    for (char &c : name) {
        c = c == '_' ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return name;
}

Scope scope_of(const pluginv1::Surface &s) {
    auto list = [](const auto &repeated) {
        return std::vector<std::string>(repeated.begin(), repeated.end());
    };
    return Scope{list(s.capabilities()), list(s.streams()), list(s.commands()), list(s.queries()),
                 list(s.occurrences())};
}

// Binds the unit's own socket.
int bind_unit(const std::string &path) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        throw std::runtime_error("the unit's socket " + path + " cannot be bound: the path is too long");
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    ::unlink(path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 ||
        ::listen(fd, 16) != 0) {
        int code = errno;
        if (fd >= 0) {
            ::close(fd);
        }
        throw std::runtime_error("the unit's socket " + path + " cannot be bound: " + std::strerror(code));
    }
    return fd;
}

// The producer's side of the shared ring, layout 1: a frame is published into the slot its sequence
// selects, and every reader waiting on the shared word is woken.
class Ring {
  public:
    // Maps the ring a descriptor names, for writing, and reads its geometry from its header; null, and the
    // reason, when the memory is not a ring this library writes.
    static std::unique_ptr<Ring> open(int fd, std::string *why) {
        struct stat info {};
        if (::fstat(fd, &info) != 0 || info.st_size < static_cast<off_t>(header_size)) {
            *why = "the memory handed is shorter than a ring's header";
            return nullptr;
        }
        auto size = static_cast<std::size_t>(info.st_size);
        void *mem = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            *why = std::string("the ring cannot be mapped: ") + std::strerror(errno);
            return nullptr;
        }
        std::unique_ptr<Ring> ring(new Ring(static_cast<unsigned char *>(mem), size));
        std::uint32_t version, slots, capacity;
        std::memcpy(&version, ring->mem_ + 8, 4);
        std::memcpy(&slots, ring->mem_ + 12, 4);
        std::memcpy(&capacity, ring->mem_ + 16, 4);
        if (std::memcmp(ring->mem_, "YOKERING", 8) != 0) {
            *why = "the memory handed is not a ring";
        } else if (version != 1) {
            *why = "the ring is of layout " + std::to_string(version) + "; this library writes layout 1";
        } else if (slots == 0 ||
                   header_size + static_cast<std::uint64_t>(slots) * (slot_header + capacity) > size) {
            *why = "the ring's geometry, " + std::to_string(slots) + " slots of " + std::to_string(capacity) +
                   " bytes, does not fit its " + std::to_string(size) + " bytes";
        } else {
            ring->slots_ = slots;
            ring->capacity_ = capacity;
            ring->published_ =
                __atomic_load_n(reinterpret_cast<std::uint64_t *>(ring->mem_ + 24), __ATOMIC_ACQUIRE);
            return ring;
        }
        return nullptr;
    }

    ~Ring() { ::munmap(mem_, size_); }
    Ring(const Ring &) = delete;
    Ring &operator=(const Ring &) = delete;

    // Writes one frame and wakes every waiter; false, and the reason, for a frame larger than a slot.
    bool publish(std::uint64_t clock, std::string_view payload, std::string *why) {
        if (payload.size() > capacity_) {
            *why = "the frame is " + std::to_string(payload.size()) +
                   " bytes, and a slot of this ring holds " + std::to_string(capacity_);
            return false;
        }
        std::uint64_t n = published_ + 1;
        unsigned char *slot = mem_ + header_size + ((n - 1) % slots_) * (slot_header + capacity_);
        auto *sequence = reinterpret_cast<std::uint64_t *>(slot);
        __atomic_store_n(sequence, 0, __ATOMIC_RELEASE);
        std::memcpy(slot + 8, &clock, 8);
        auto length = static_cast<std::uint32_t>(payload.size());
        std::memcpy(slot + 16, &length, 4);
        std::memcpy(slot + slot_header, payload.data(), payload.size());
        __atomic_store_n(sequence, n, __ATOMIC_RELEASE);
        __atomic_store_n(reinterpret_cast<std::uint64_t *>(mem_ + 24), n, __ATOMIC_RELEASE);
        auto *wake = reinterpret_cast<std::uint32_t *>(mem_ + 32);
        __atomic_add_fetch(wake, 1, __ATOMIC_ACQ_REL);
        // A reader in another process waits on this word, so the wake is shared and not private.
        ::syscall(SYS_futex, wake, FUTEX_WAKE, 0x7fffffff, nullptr, nullptr, 0);
        published_ = n;
        return true;
    }

  private:
    static constexpr std::size_t header_size = 64, slot_header = 32;

    Ring(unsigned char *mem, std::size_t size) : mem_(mem), size_(size) {}

    unsigned char *mem_;
    std::size_t size_;
    std::uint32_t slots_ = 0, capacity_ = 0;
    std::uint64_t published_ = 0;
};

// One activated stream: the library's connection to its transport, and the next sequence. On the shared
// ring the connection is held for the stream's life, and the frames go into the ring.
struct Flow {
    int fd = -1;
    bool framed = false;
    // A stream socket: each message is written whole, after its length as a u32 little-endian.
    bool lengthed = false;
    std::unique_ptr<Ring> ring;
    std::mutex mu;
    std::uint64_t next = 0;

    ~Flow() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

// Reaches a stream's ring: connects to the socket the activation names and takes the descriptor the Core
// hands the first connection, on one byte; the reason when it cannot.
std::shared_ptr<Flow> connect_ring(const pluginv1::Control::Activate &a, std::string *why) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (a.address().size() >= sizeof addr.sun_path) {
        *why =
            "the ring of " + a.stream() + " at " + a.address() + " cannot be reached: the path is too long";
        return nullptr;
    }
    std::memcpy(addr.sun_path, a.address().c_str(), a.address().size() + 1);
    auto f = std::make_shared<Flow>();
    f->fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (f->fd < 0 || ::connect(f->fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        *why = "the ring of " + a.stream() + " at " + a.address() +
               " cannot be reached: " + std::strerror(errno);
        return nullptr;
    }
    char byte;
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = control;
    m.msg_controllen = sizeof control;
    if (::recvmsg(f->fd, &m, MSG_CMSG_CLOEXEC) < 0) {
        *why = "the ring of " + a.stream() + ": no descriptor was handed: " + std::strerror(errno);
        return nullptr;
    }
    cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (c == nullptr || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
        *why = "the ring of " + a.stream() + ": no descriptor was handed";
        return nullptr;
    }
    int memory;
    std::memcpy(&memory, CMSG_DATA(c), sizeof memory);
    std::string fault;
    f->ring = Ring::open(memory, &fault);
    ::close(memory);
    if (f->ring == nullptr) {
        *why = "the ring of " + a.stream() + ": " + fault;
        return nullptr;
    }
    return f;
}

// Reaches the transport an activation names, as the Core created it; the reason when it cannot.
std::shared_ptr<Flow> connect_flow(const pluginv1::Control::Activate &a, std::string *why) {
    if (a.transport() == pluginv1::Control::Activate::TRANSPORT_SHARED_OBJECT) {
        return connect_ring(a, why);
    }
    int type;
    switch (a.transport()) {
    case pluginv1::Control::Activate::TRANSPORT_ORDERED:
        type = SOCK_SEQPACKET;
        break;
    case pluginv1::Control::Activate::TRANSPORT_FRAMED:
        type = SOCK_DGRAM;
        break;
    case pluginv1::Control::Activate::TRANSPORT_ORDERED_STREAM:
    case pluginv1::Control::Activate::TRANSPORT_FRAMED_STREAM:
        type = SOCK_STREAM;
        break;
    default:
        *why = "the transport " +
               spoken(pluginv1::Control::Activate::Transport_Name(a.transport()), "TRANSPORT_") + " of " +
               a.stream() + " is not one this library reaches";
        return nullptr;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (a.address().size() >= sizeof addr.sun_path) {
        *why = "the transport of " + a.stream() + " at " + a.address() +
               " cannot be reached: the path is too long";
        return nullptr;
    }
    std::memcpy(addr.sun_path, a.address().c_str(), a.address().size() + 1);
    auto f = std::make_shared<Flow>();
    f->framed = type == SOCK_DGRAM || a.transport() == pluginv1::Control::Activate::TRANSPORT_FRAMED_STREAM;
    f->lengthed = type == SOCK_STREAM;
    f->fd = ::socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (f->fd < 0 || ::connect(f->fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        *why = "the transport of " + a.stream() + " at " + a.address() +
               " cannot be reached: " + std::strerror(errno);
        return nullptr;
    }
    return f;
}

} // namespace

std::string Declaration::manifest() const {
    std::ostringstream out;
    out << "manifest: 1\nid: " << yaml_quoted(id) << "\nprotocol: " << plugin_contract() << "\n";
    if (!needs.empty()) {
        out << "needs:\n";
        for (const auto &need : needs) {
            out << "  - " << yaml_quoted(need) << "\n";
        }
    }
    if (!streams.empty()) {
        out << "streams:\n";
        for (const auto &s : streams) {
            out << "  - id: " << yaml_quoted(s.id) << "\n";
            if (s.tolerates_loss) {
                out << "    tolerates_loss: true\n";
            }
            if (s.tolerates_reorder) {
                out << "    tolerates_reorder: true\n";
            }
            if (s.max_frame > 0) {
                out << "    max_frame: " << s.max_frame << "\n";
            }
            if (s.family) {
                out << "    family: true\n";
            }
            if (s.instances > 0) {
                out << "    instances: " << s.instances << "\n";
            }
            if (!s.label.empty()) {
                out << "    label: " << yaml_quoted(s.label) << "\n";
            }
            if (s.stops_unwatched) {
                out << "    stops_unwatched: true\n";
            }
        }
    }
    ids(out, "commands", commands);
    ids(out, "queries", queries);
    ids(out, "occurrences", occurrences);
    if (!uses.empty()) {
        out << "uses:\n";
        for (const auto &[need, use] : uses) {
            out << "  " << yaml_quoted(need)
                << (use.questions.empty() && use.streams.empty() ? ": {}\n" : ":\n");
            for (const auto &[key, list] :
                 {std::pair{"questions", &use.questions}, std::pair{"streams", &use.streams}}) {
                if (list->empty()) {
                    continue;
                }
                out << "    " << key << ":\n";
                for (const auto &id : *list) {
                    out << "      - " << yaml_quoted(id) << "\n";
                }
            }
        }
    }
    if (!rewrites.empty()) {
        out << "rewrites:\n";
        for (const auto &name : rewrites) {
            out << "  - " << yaml_quoted(name) << "\n";
        }
    }
    if (!capabilities.empty()) {
        out << "capabilities:\n";
        for (const auto &c : capabilities) {
            out << "  - name: " << yaml_quoted(c.name) << "\n    governs:\n";
            if (c.governs.kind == Governs::use_query || c.governs.kind == Governs::use_stream) {
                out << "      use:\n        need: " << yaml_quoted(c.governs.need) << "\n        "
                    << (c.governs.kind == Governs::use_query ? "query" : "stream") << ": "
                    << yaml_quoted(c.governs.id) << "\n";
                continue;
            }
            out << "      " << governed(c.governs.kind) << ": " << yaml_quoted(c.governs.id) << "\n";
        }
    }
    return out.str();
}

struct Unit::State {
    Admission admission;
    std::shared_ptr<grpc::Channel> channel;
    grpc::ClientContext context;
    std::unique_ptr<grpc::ClientReaderWriter<pluginv1::Envelope, pluginv1::Envelope>> stream;
    int listener = -1;
    std::string bind;
    std::unique_ptr<Envelopes> envelopes;
    std::chrono::nanoseconds interval{0};
    std::thread reader, beater;

    std::mutex mu;
    std::condition_variable changed;
    std::deque<Event> events;
    bool handed_end = false;
    bool ended = false, closing = false;
    Clock::time_point close_by;
    std::map<std::string, std::shared_ptr<Flow>> active;
    // The declaration's families, by identifier, and the members offered and not withdrawn, by name.
    std::map<std::string, Stream, std::less<>> families;
    std::map<std::string, Offered> offered;

    // One write at a time, and none once this side of the stream is done.
    std::mutex writing;
    bool writes_done = false;

    // The author's last health report, which every beat repeats; none until one. Held while a report is
    // read and sent, so a beat never sends a report older than one the author has already sent.
    std::mutex reporting;
    std::optional<pluginv1::Health> last;

    void push(Event event) {
        std::lock_guard<std::mutex> lock(mu);
        events.push_back(std::move(event));
        changed.notify_all();
    }

    // Seals e — as an answer to `to`, where there is one — and sends it on the Session.
    void send(pluginv1::Envelope &e, const std::string *to = nullptr) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (ended) {
                throw Refusal("session.revoked", "the Session has ended");
            }
        }
        if (to != nullptr) {
            envelopes->answer(*to, e);
        } else {
            envelopes->seal(e);
        }
        std::lock_guard<std::mutex> lock(writing);
        if (!writes_done) {
            stream->Write(e);
        }
    }

    void acknowledge(const std::string &to, pluginv1::Ack::Outcome outcome, const std::string &line) {
        pluginv1::Envelope e;
        e.mutable_ack()->set_outcome(outcome);
        e.mutable_ack()->set_line(line);
        try {
            send(e, &to);
        } catch (const Refusal &) {
            // The Session ended while the activation was being answered: nobody is left to tell.
        }
    }

    // Ends the Session once: the end is handed over and nothing follows it.
    void finish(Ended end) {
        std::map<std::string, std::shared_ptr<Flow>> flows;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (ended) {
                return;
            }
            ended = true;
            flows.swap(active);
            events.push_back(std::move(end));
            changed.notify_all();
        }
        for (auto &[name, f] : flows) {
            ::shutdown(f->fd, SHUT_RDWR);
        }
        context.TryCancel();
        if (listener >= 0) {
            ::close(listener);
            listener = -1;
            ::unlink(bind.c_str());
        }
    }

    void handle(const pluginv1::Envelope &e) {
        if (e.has_session() && e.session().has_revoked()) {
            const auto &r = e.session().revoked();
            finish(Ended{false, spoken(pluginv1::SessionMessage::Revoked::Cause_Name(r.cause()), "CAUSE_"),
                         r.line()});
        } else if (e.has_control() && e.control().has_command()) {
            const auto &c = e.control().command();
            push(Command{e.message_id(), c.type(), c.payload()});
        } else if (e.has_control() && e.control().has_activate()) {
            const auto &a = e.control().activate();
            std::string why;
            std::shared_ptr<Flow> f = connect_flow(a, &why);
            if (f == nullptr) {
                acknowledge(e.message_id(), pluginv1::Ack::OUTCOME_FAILED, why);
                return;
            }
            std::shared_ptr<Flow> former;
            {
                std::lock_guard<std::mutex> lock(mu);
                former = std::exchange(active[a.stream()], f);
            }
            if (former != nullptr) {
                ::shutdown(former->fd, SHUT_RDWR);
            }
            acknowledge(e.message_id(), pluginv1::Ack::OUTCOME_DONE, "");
            push(Activated{a.stream(),
                           spoken(pluginv1::Control::Activate::Transport_Name(a.transport()), "TRANSPORT_"),
                           a.address()});
        } else if (e.has_control() && e.control().has_stop()) {
            const std::string &stream_id = e.control().stop().stream();
            std::shared_ptr<Flow> f;
            {
                std::lock_guard<std::mutex> lock(mu);
                auto found = active.find(stream_id);
                if (found != active.end()) {
                    f = found->second;
                    active.erase(found);
                }
            }
            if (f != nullptr) {
                ::shutdown(f->fd, SHUT_RDWR);
            }
            acknowledge(e.message_id(), pluginv1::Ack::OUTCOME_DONE, "");
            push(Stopped{stream_id});
        } else if (e.has_query() && e.query().has_question()) {
            const auto &q = e.query().question();
            push(Question{e.message_id(), q.type(), q.payload(), q.asker(),
                          std::chrono::system_clock::time_point{std::chrono::milliseconds{q.deadline()}},
                          q.chain()});
        } else if (e.has_error()) {
            push(Refused{e.correlation_id(), e.error().code(), e.error().message(),
                         e.error().has_withheld() ? e.error().withheld().item() : std::string()});
        }
    }

    void read() {
        pluginv1::Envelope e;
        while (stream->Read(&e)) {
            handle(e);
            e.Clear();
        }
        {
            // Nothing is written once the stream is being finished.
            std::lock_guard<std::mutex> lock(writing);
            writes_done = true;
        }
        grpc::Status status = stream->Finish();
        bool was_closing;
        {
            std::lock_guard<std::mutex> lock(mu);
            was_closing = closing;
        }
        if (was_closing) {
            finish(Ended{true, {}, {}});
        } else {
            std::string said = status.ok() ? "the Core ended it" : status.error_message();
            finish(Ended{false, "liveness lost", "the Session's stream ended: " + said});
        }
    }

    // Repeats the author's last health report at the interval the Core assigned, until the Session ends,
    // and ends a close the Core does not answer. Before the author's first report it sends nothing: a
    // grade is the author's statement, and a unit that never reports loses its liveness as a unit that
    // sends nothing does.
    void beat() {
        std::optional<Clock::time_point> next_beat;
        if (interval.count() > 0) {
            next_beat = Clock::now() + interval;
        }
        std::unique_lock<std::mutex> lock(mu);
        while (!ended) {
            std::optional<Clock::time_point> wake = next_beat;
            if (closing && (!wake || close_by < *wake)) {
                wake = close_by;
            }
            if (!wake) {
                changed.wait(lock);
                continue;
            }
            if (Clock::now() < *wake) {
                changed.wait_until(lock, *wake);
                continue;
            }
            if (closing && Clock::now() >= close_by) {
                // The Core ends the stream on a CLOSE; if it does not, the departure still is one.
                lock.unlock();
                finish(Ended{true, {}, {}});
                lock.lock();
                continue;
            }
            if (next_beat && Clock::now() >= *next_beat) {
                *next_beat += interval;
                lock.unlock();
                {
                    std::lock_guard<std::mutex> report(reporting);
                    if (last) {
                        pluginv1::Envelope e;
                        *e.mutable_health() = *last;
                        try {
                            send(e);
                        } catch (const Refusal &) {
                        }
                    }
                }
                lock.lock();
            }
        }
    }
};

namespace {

// Names the process after its executable. The Core starts a unit through the descriptor it took the
// executable's digest through, and the kernel names a process after the path executed — /proc/self/fd/3,
// so 3 in every list of processes and in the journal. The name is the executable's, from the first argument
// the Core passes, cut to the kernel's 15 bytes; where it cannot be read or written, nothing is said.
void name_the_process() {
    std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
    std::string first;
    if (!std::getline(cmdline, first, '\0')) {
        return;
    }
    std::string name = first.substr(first.find_last_of('/') + 1);
    if (name.empty()) {
        return;
    }
    std::ofstream("/proc/self/comm") << name.substr(0, 15);
}

} // namespace

Unit::Unit(std::unique_ptr<State> state) : state_(std::move(state)) {}

std::unique_ptr<Unit> Unit::start(const Declaration &declaration) {
    return start(declaration, [](const char *name) { return std::getenv(name); });
}

std::unique_ptr<Unit> Unit::start(const Declaration &declaration, const Getenv &getenv) {
    Env env = environment(getenv);
    name_the_process();
    // Bind before registering: registered and unreachable is the one order that is wrong.
    int listener = bind_unit(env.bind);
    auto release = [&] {
        ::close(listener);
        ::unlink(env.bind.c_str());
    };

    pluginv1::RegisterRequest request;
    request.set_plugin(env.plugin);
    request.set_unit(env.unit);
    request.set_token(env.token);
    request.set_protocol(static_cast<std::uint32_t>(plugin_contract()));
    request.set_language("cpp");
    request.set_sdk_line(sdk_line);
    // This library writes the shared ring, so a stream of it that tolerates loss may be carried there.
    request.add_transports(pluginv1::Control::Activate::TRANSPORT_SHARED_OBJECT);
    request.add_transports(pluginv1::Control::Activate::TRANSPORT_ORDERED_STREAM);
    request.add_transports(pluginv1::Control::Activate::TRANSPORT_FRAMED_STREAM);
    // This library offers a family's members, so a Manifest may declare a family.
    request.set_families(true);
    // The surface the registration claims: the declaration again, from the same value.
    auto *claimed = request.mutable_declared();
    for (const auto &c : declaration.capabilities) {
        claimed->add_capabilities(c.name);
    }
    for (const auto &s : declaration.streams) {
        claimed->add_streams(s.id);
    }
    claimed->mutable_commands()->Add(declaration.commands.begin(), declaration.commands.end());
    claimed->mutable_queries()->Add(declaration.queries.begin(), declaration.queries.end());
    claimed->mutable_occurrences()->Add(declaration.occurrences.begin(), declaration.occurrences.end());

    auto channel = dial(env.socket);
    pluginv1::RegisterResponse response;
    grpc::ClientContext registering;
    grpc::Status status = pluginv1::Register::NewStub(channel)->Register(&registering, request, &response);
    if (!status.ok()) {
        release();
        throw std::runtime_error("the registration at " + env.socket + " failed: " + status.error_message());
    }
    if (response.outcome() == pluginv1::RegisterResponse::OUTCOME_REFUSED) {
        release();
        throw Refusal(response.code(), response.message(),
                      spoken(pluginv1::Stage_Name(response.stage()), "STAGE_"));
    }

    auto state = std::make_unique<State>();
    State &s = *state;
    s.admission.restricted =
        response.outcome() == pluginv1::RegisterResponse::OUTCOME_ACCEPTED_WITH_RESTRICTIONS;
    s.admission.granted = scope_of(response.granted());
    s.admission.withheld = scope_of(response.withheld());
    if (response.has_heartbeat()) {
        const auto &i = response.heartbeat().interval();
        s.interval = std::chrono::seconds(i.seconds()) + std::chrono::nanoseconds(i.nanos());
    }
    s.envelopes = std::make_unique<Envelopes>(response.session_id());
    for (const auto &stream : declaration.streams) {
        if (stream.family) {
            s.families.emplace(stream.id, stream);
        }
    }
    s.channel = channel;
    s.listener = listener;
    s.bind = env.bind;
    s.stream = pluginv1::Session::NewStub(channel)->Open(&s.context);

    pluginv1::Envelope open;
    open.mutable_session()->mutable_open();
    s.send(open);
    s.reader = std::thread([&s] { s.read(); });
    s.beater = std::thread([&s] { s.beat(); });
    return std::unique_ptr<Unit>(new Unit(std::move(state)));
}

Unit::~Unit() {
    State &s = *state_;
    s.finish(Ended{true, {}, {}});
    if (s.reader.joinable()) {
        s.reader.join();
    }
    if (s.beater.joinable()) {
        s.beater.join();
    }
}

const Admission &Unit::admission() const { return state_->admission; }

std::optional<Event> Unit::next() {
    State &s = *state_;
    std::unique_lock<std::mutex> lock(s.mu);
    s.changed.wait(lock, [&s] { return !s.events.empty() || s.handed_end; });
    if (s.events.empty()) {
        return std::nullopt;
    }
    Event event = std::move(s.events.front());
    s.events.pop_front();
    s.handed_end = s.handed_end || std::holds_alternative<Ended>(event);
    return event;
}

std::optional<Event> Unit::next(std::chrono::milliseconds wait) {
    State &s = *state_;
    std::unique_lock<std::mutex> lock(s.mu);
    if (!s.changed.wait_for(lock, wait, [&s] { return !s.events.empty() || s.handed_end; }) ||
        s.events.empty()) {
        return std::nullopt;
    }
    Event event = std::move(s.events.front());
    s.events.pop_front();
    s.handed_end = s.handed_end || std::holds_alternative<Ended>(event);
    return event;
}

bool Unit::done() const {
    std::lock_guard<std::mutex> lock(state_->mu);
    return state_->ended;
}

void Unit::close() {
    State &s = *state_;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.ended) {
            return;
        }
        s.closing = true;
        s.close_by = Clock::now() + close_grace;
        s.changed.notify_all();
    }
    pluginv1::Envelope e;
    e.mutable_session()->mutable_close();
    s.send(e);
    std::lock_guard<std::mutex> lock(s.writing);
    if (!s.writes_done) {
        s.stream->WritesDone();
        s.writes_done = true;
    }
}

void Unit::ack(const Command &command, Outcome outcome, std::string_view line) {
    pluginv1::Envelope e;
    e.mutable_ack()->set_outcome(static_cast<pluginv1::Ack::Outcome>(outcome));
    e.mutable_ack()->set_line(std::string(line));
    state_->send(e, &command.id);
}

void Unit::answer(const Question &question, std::string_view payload) {
    pluginv1::Envelope e;
    e.mutable_query()->mutable_answer()->set_payload(std::string(payload));
    state_->send(e, &question.id);
}

void Unit::fail(std::string_view about, std::string_view code, std::string_view message) {
    pluginv1::Envelope e;
    e.mutable_error()->set_code(std::string(code));
    e.mutable_error()->set_message(std::string(message));
    const std::string to(about);
    state_->send(e, &to);
}

void Unit::report(std::string_view occurrence, Severity severity, std::string_view line,
                  std::string_view detail) {
    if (!severity.stated()) {
        throw std::runtime_error("an occurrence is reported with the author's severity, and none was stated");
    }
    if (severity.value() > 99) {
        throw std::runtime_error("a severity runs from 0 to 99, and " + std::to_string(severity.value()) +
                                 " is not one");
    }
    pluginv1::Envelope e;
    auto *event = e.mutable_event();
    event->set_occurrence(std::string(occurrence));
    event->set_severity(severity.value());
    event->set_line(std::string(line));
    event->set_detail(std::string(detail));
    state_->send(e);
}

void Unit::health(unsigned grade, std::string_view line) {
    if (grade > 99) {
        throw std::runtime_error("a grade runs from 0 to 99, and " + std::to_string(grade) + " is not one");
    }
    State &s = *state_;
    std::lock_guard<std::mutex> lock(s.reporting);
    pluginv1::Health health;
    health.set_grade(grade);
    health.set_line(std::string(line));
    s.last = health;
    pluginv1::Envelope e;
    *e.mutable_health() = health;
    s.send(e);
}

namespace {

constexpr std::size_t key_width = 16;
constexpr std::size_t label_ceiling = 64;

bool key_ok(std::string_view key) {
    if (key.empty() || key.size() > key_width) {
        return false;
    }
    for (char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

bool label_ok(std::string_view label) {
    if (label.size() > label_ceiling) {
        return false;
    }
    for (unsigned char c : label) {
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

} // namespace

Offered Unit::offer(std::string_view family, std::string_view key, const Offer &o) {
    State &s = *state_;
    std::string member = std::string(family) + "." + std::string(key);
    auto f = s.families.find(family);
    if (f == s.families.end()) {
        throw Refusal("scope.undeclared", "the Plugin declares no family " + std::string(family));
    }
    const auto &granted = s.admission.granted.streams;
    if (std::find(granted.begin(), granted.end(), family) == granted.end()) {
        throw Refusal("scope.withheld", "the family " + std::string(family) + " is declared and not granted");
    }
    if (!key_ok(key)) {
        throw Refusal("stream.member.key", "the key \"" + std::string(key) + "\" is not [a-z0-9-], 1 to " +
                                               std::to_string(key_width) + " bytes");
    }
    const unsigned instances = f->second.instances ? f->second.instances : 8;
    const std::uint64_t largest = f->second.max_frame ? f->second.max_frame : std::uint64_t{1} << 20;
    Offered offered{member, std::string(family), std::string(key), o.max_frame ? o.max_frame : largest,
                    o.label.empty() ? f->second.label : o.label};
    {
        std::lock_guard<std::mutex> lock(s.mu);
        if (s.offered.count(member) > 0) {
            throw Refusal("stream.member.offered", "the member " + member + " is already offered");
        }
        unsigned count = 0;
        for (const auto &[name, m] : s.offered) {
            count += m.family == family ? 1 : 0;
        }
        if (count >= instances) {
            throw Refusal("stream.family.full", "the family " + std::string(family) + " already has its " +
                                                    std::to_string(instances) + " members");
        }
        if (o.max_frame > largest) {
            throw Refusal("stream.member.max_frame",
                          "the member's largest frame, " + std::to_string(o.max_frame) +
                              " bytes, is above the family's " + std::to_string(largest));
        }
        if (!label_ok(o.label)) {
            throw Refusal("stream.member.label", "the label \"" + o.label +
                                                     "\" is not printable ASCII of at most " +
                                                     std::to_string(label_ceiling) + " bytes");
        }
        s.offered.emplace(member, offered);
    }
    pluginv1::Envelope e;
    auto *message = e.mutable_session()->mutable_stream_offer();
    message->set_family(std::string(family));
    message->set_key(std::string(key));
    message->set_max_frame(o.max_frame);
    message->set_label(o.label);
    try {
        s.send(e);
    } catch (...) {
        std::lock_guard<std::mutex> lock(s.mu);
        s.offered.erase(member);
        throw;
    }
    return offered;
}

void Unit::withdraw(std::string_view family, std::string_view key) {
    State &s = *state_;
    std::string member = std::string(family) + "." + std::string(key);
    std::shared_ptr<Flow> f;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        auto found = s.active.find(member);
        if (found != s.active.end()) {
            f = found->second;
            s.active.erase(found);
        }
        known = s.offered.erase(member) > 0;
    }
    if (f != nullptr) {
        ::shutdown(f->fd, SHUT_RDWR);
    }
    if (!known) {
        throw Refusal("stream.member.unknown", "the member " + member + " is not offered");
    }
    pluginv1::Envelope e;
    auto *message = e.mutable_session()->mutable_stream_withdraw();
    message->set_family(std::string(family));
    message->set_key(std::string(key));
    s.send(e);
}

std::vector<Offered> Unit::offers() const {
    State &s = *state_;
    std::lock_guard<std::mutex> lock(s.mu);
    std::vector<Offered> out;
    for (const auto &[name, m] : s.offered) {
        out.push_back(m);
    }
    return out;
}

void Unit::emit(std::string_view stream, std::string_view payload) {
    State &s = *state_;
    std::shared_ptr<Flow> f;
    {
        std::lock_guard<std::mutex> lock(s.mu);
        auto found = s.active.find(std::string(stream));
        if (found != s.active.end()) {
            f = found->second;
        }
    }
    if (f == nullptr) {
        throw Refusal("stream.inactive", "the stream " + std::string(stream) + " has not been activated");
    }
    std::lock_guard<std::mutex> lock(f->mu);
    std::uint64_t sequence = ++f->next;
    if (f->ring != nullptr) {
        std::string why;
        if (!f->ring->publish(static_cast<std::uint64_t>(now_ns()), payload, &why)) {
            f->next--;
            // Refused as an oversized datagram is on the framed transport: the transport took nothing.
            throw Refusal("stream.inactive",
                          "the transport of " + std::string(stream) + " took nothing: " + why);
        }
        return;
    }
    std::string message;
    if (f->framed) {
        message.resize(16);
        auto clock = static_cast<std::uint64_t>(now_ns());
        for (int i = 0; i < 8; i++) {
            message[i] = static_cast<char>(sequence >> (8 * i));
            message[8 + i] = static_cast<char>(clock >> (8 * i));
        }
        message.append(payload);
    } else {
        pluginv1::Envelope e;
        e.mutable_data()->set_sequence(sequence);
        e.mutable_data()->set_payload(std::string(payload));
        s.envelopes->seal(e);
        message = e.SerializeAsString();
    }
    if (f->lengthed) {
        // On a stream socket the message follows its length, and is written whole.
        std::string prefixed(4, '\0');
        for (int i = 0; i < 4; i++) {
            prefixed[i] = static_cast<char>(message.size() >> (8 * i));
        }
        prefixed.append(message);
        std::size_t sent = 0;
        while (sent < prefixed.size()) {
            ssize_t n = ::send(f->fd, prefixed.data() + sent, prefixed.size() - sent, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                throw Refusal("stream.inactive", "the transport of " + std::string(stream) +
                                                     " took nothing: " + std::strerror(errno));
            }
            sent += static_cast<std::size_t>(n);
        }
        return;
    }
    if (::send(f->fd, message.data(), message.size(), MSG_NOSIGNAL) < 0) {
        throw Refusal("stream.inactive",
                      "the transport of " + std::string(stream) + " took nothing: " + std::strerror(errno));
    }
}

void rewrite(const std::string &path, std::string_view value) {
    auto slash = path.rfind('/');
    std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
    std::string next = dir + "/value.new";
    auto fail = [&](const char *what) {
        int e = errno;
        ::unlink(next.c_str());
        throw std::system_error(e, std::generic_category(),
                                "the secret at " + path + " cannot be rewritten: " + next + " was not " +
                                    what);
    };
    int fd = ::open(next.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        fail("written");
    }
    for (std::size_t at = 0; at < value.size();) {
        ssize_t n = ::write(fd, value.data() + at, value.size() - at);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            ::close(fd);
            fail("written");
        }
        at += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        fail("flushed");
    }
    if (::close(fd) != 0) {
        fail("closed");
    }
    if (::rename(next.c_str(), path.c_str()) != 0) {
        fail("renamed over its value");
    }
    int d = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (d >= 0) {
        ::fsync(d);
        ::close(d);
    }
}

} // namespace yoke::plugin
