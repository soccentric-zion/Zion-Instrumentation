// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file test/support/fake_hq.h
 * @brief An AgentLink server with TLS that behaves like the gateway, and fails on request.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "support/test_tls.h"
#include "zionhq/agent.grpc.pb.h"

namespace instr_test
{

/// @brief HQ as a device sees it. Durable frames are stored once per (epoch, seq) and acked.
class FakeHq final : public zionhq::agent::AgentLink::Service
{
  public:
    using AgentFrame = zionhq::agent::AgentFrame;
    using ServerFrame = zionhq::agent::ServerFrame;

    explicit FakeHq(PemPair pair) : pair_(std::move(pair))
    {
        start();
    }
    ~FakeHq() override
    {
        stop();
    }
    /// @brief Listen, on the same port as before after a stop().
    void start()
    {
        grpc::SslServerCredentialsOptions ssl;
        ssl.pem_key_cert_pairs.push_back({pair_.key, pair_.cert});
        grpc::ServerBuilder b;
        b.AddListeningPort("127.0.0.1:" + std::to_string(port_), grpc::SslServerCredentials(ssl), &port_);
        b.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
        b.RegisterService(this);
        server_ = b.BuildAndStart();
        if (!server_) throw std::runtime_error("fake HQ cannot listen");
    }
    void stop()
    {
        if (!server_) return;
        server_->Shutdown(std::chrono::system_clock::now());
        server_->Wait();
        server_.reset();
    }
    std::string endpoint() const
    {
        return "localhost:" + std::to_string(port_);
    }
    void set_certificate(PemPair p)
    {
        pair_ = std::move(p);
    }

    /// @brief Everything below is guarded by mu.
    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, std::string> pairing_errors;  ///< Token to PairingResult.error; "" = accepted once.
    std::string signing_key;                            ///< Given out at pairing.
    std::string credential = "credential-1";            ///< The valid credential.
    std::map<std::pair<std::string, uint64_t>, AgentFrame> stored; ///< Durable frames.
    std::vector<uint64_t> order;                        ///< seq in the order first stored.
    int repeats = 0;                                    ///< Durable frames received again.
    std::vector<AgentFrame> live;                       ///< Frames without seq, except heartbeats.
    int heartbeats = 0;                                 ///< Heartbeats received.
    int connections = 0;                                ///< Streams authenticated.
    int refused = 0;                                    ///< Streams refused.
    int kill_after = 0;                                 ///< End the stream after this many durable frames, once.
    bool kill_before_ack = false;                       ///< …having stored but not acked the last one.
    std::string upload_url = "https://storage.example/put"; ///< Answer to every upload request.
    bool withhold_acks = false;                         ///< Store but never ack.
    bool drop_when_greeted = false;                     ///< End every stream after the first heartbeat ack.
    bool mute = false;                                  ///< Answer nothing at all.
    int heartbeat_interval_s = 1;                       ///< Asked of the device.
    int64_t time_offset_ms = 0;                         ///< HQ's clock minus ours.
    std::deque<ServerFrame> to_send;                    ///< Sent on the next open stream.

    /// @brief Wait for a condition on the fields above.
    template <typename F> bool wait(F f, double seconds = 15)
    {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::duration<double>(seconds), f);
    }
    void send(ServerFrame f)
    {
        std::lock_guard<std::mutex> lk(mu);
        to_send.push_back(std::move(f));
    }

    grpc::Status Connect(grpc::ServerContext* ctx, grpc::ServerReaderWriter<ServerFrame, AgentFrame>* stream) override
    {
        AgentFrame f;
        if (!stream->Read(&f)) return grpc::Status::OK;
        if (f.has_pairing_handshake())
        {
            stream->Write(pair(f.pairing_handshake().pairing_token()));
            return grpc::Status::OK;
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!f.has_heartbeat()) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "first frame");
            if (f.heartbeat().device_id() != "device-1" || f.heartbeat().credential_token() != credential)
            {
                ++refused;
                cv.notify_all();
                return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "invalid credential");
            }
            ++connections;
        }
        std::mutex write_mu;
        std::atomic<bool> over{false};
        std::thread pusher([&] {
            while (!over && !ctx->IsCancelled())
            {
                ServerFrame out;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (!to_send.empty())
                    {
                        out = to_send.front();
                        to_send.pop_front();
                    }
                }
                if (out.body_case() != ServerFrame::BODY_NOT_SET)
                {
                    std::lock_guard<std::mutex> lk(write_mu);
                    stream->Write(out);
                    continue;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        const grpc::Status end = receive(f, stream, write_mu);
        over = true;
        pusher.join();
        return end;
    }

  private:
    ServerFrame pair(const std::string& token)
    {
        std::lock_guard<std::mutex> lk(mu);
        ServerFrame out;
        auto* r = out.mutable_pairing_result();
        auto it = pairing_errors.find(token);
        if (it == pairing_errors.end()) { r->set_error("token_unknown: This pairing token is not known to HQ."); }
        else if (!it->second.empty()) { r->set_error(it->second); }
        else
        {
            r->set_success(true);
            r->set_device_id("device-1");
            r->set_credential_token(credential);
            r->set_config_signing_public_key(signing_key);
            it->second = "token_used: This pairing token was already used or replaced.";
        }
        return out;
    }
    grpc::Status receive(AgentFrame f, grpc::ServerReaderWriter<ServerFrame, AgentFrame>* stream, std::mutex& write_mu)
    {
        int durable = 0;
        do {
            ServerFrame out;
            bool die = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (f.seq())
                {
                    if (stored.emplace(std::make_pair(f.spool_epoch(), f.seq()), f).second) { order.push_back(f.seq()); }
                    else { ++repeats; }
                    die = kill_after && ++durable >= kill_after;
                    if (die) kill_after = 0;
                    if (!withhold_acks && !(die && kill_before_ack))
                    {
                        out.mutable_frame_ack()->set_spool_epoch(f.spool_epoch());
                        out.mutable_frame_ack()->set_up_to_seq(f.seq());
                    }
                }
                else if (f.has_heartbeat())
                {
                    ++heartbeats;
                    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                    out.mutable_heartbeat_ack()->set_server_time_unix_ms(now + time_offset_ms);
                    out.mutable_heartbeat_ack()->set_next_heartbeat_interval_s(heartbeat_interval_s);
                }
                else
                {
                    live.push_back(f);
                    if (f.has_log_upload_request())
                    {
                        out.mutable_signed_upload_url()->set_request_ref(f.log_upload_request().request_ref());
                        out.mutable_signed_upload_url()->set_upload_url(upload_url);
                    }
                }
                if (mute) out.Clear();
                cv.notify_all();
            }
            if (out.body_case() != ServerFrame::BODY_NOT_SET)
            {
                std::lock_guard<std::mutex> lk(write_mu);
                stream->Write(out);
            }
            if (die || (drop_when_greeted && out.has_heartbeat_ack())) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "gateway restarting");
        } while (stream->Read(&f));
        return grpc::Status::OK;
    }

    PemPair pair_;                          ///< Server certificate.
    int port_ = 0;                          ///< Listening port.
    std::unique_ptr<grpc::Server> server_;  ///< The server.
};

} // namespace instr_test
