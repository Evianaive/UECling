#pragma once

#include "ScriptArtifactInputs.h"
#include "ClingInterpreterChannelWin.h"
#include <thread>

namespace uecling::sbp {
// The compiler child may never start threads. Send a batch through its
// existing controller. Only a non-cloning Worker serves the comparisons.
// Each side uses the outstanding request sequence. Usual replies are JSON
// objects, while the optional intermediate frame is a JSON array.
struct PathChecks final : CheckService {
  static constexpr size_t Limit = 20000;
  UEClingIPC::FChannel *Wire;
  LONG Sequence;
  size_t Completed = 0;
  bool TransportError = false;

  PathChecks(const json::Object &Request, UEClingIPC::FChannel *Channel, LONG Tag)
      : Wire(Request.getBoolean("script_parallel_checks").value_or(false) ? Channel : nullptr),
        Sequence(Tag) {}

  CheckService *service() {
    return Wire && !TransportError ? this : nullptr;
  }

  void report(json::Object &Reply) const {
    if (Wire) {
      Reply["script_parallel_paths"] = static_cast<int64_t>(Completed);
      Reply["script_check_failed"] = TransportError;
    }
  }

  std::optional<size_t> firstMismatch(ArrayRef<PathCheck> Rows) override {
    if (!service() || Rows.size() > Limit)
      return std::nullopt;
    json::Array Data;
    Data.reserve(Rows.size());
    for (const auto &Row : Rows)
      Data.push_back(json::Array{Row.Full, Row.Kind, Row.Hash});
    std::string Payload;
    raw_string_ostream(Payload) << json::Value(std::move(Data));
    if (Payload.size() > UEClingIPC::MaxMessageBytes / 2)
      return std::nullopt;
    TransportError = true;
    std::string Bytes;
    LONG Tag = 0;
    if (!Wire->WriteReply(Payload.data(), Payload.size(), Sequence) ||
        Wire->WaitForRequest() != WAIT_OBJECT_0 + 1 ||
        !Wire->ReadRequest(Bytes, Tag) || Tag != Sequence)
      return std::nullopt;
    auto Result = json::parse(Bytes);
    if (!Result) {
      consumeError(Result.takeError());
      return std::nullopt;
    }
    const auto *Reply = Result->getAsObject();
    if (!Reply || !Reply->getBoolean("ok").value_or(false) ||
        Reply->getString("checked").value_or("") != digest(Payload))
      return std::nullopt;
    auto Index = Reply->getInteger("first_mismatch");
    if (!Index || *Index < 0 || static_cast<uint64_t>(*Index) > Rows.size())
      return std::nullopt;
    TransportError = false;
    Completed += Rows.size();
    return static_cast<size_t>(*Index);
  }

  static json::Object serve(const json::Object &Request) {
    json::Object Error{{"ok", false}};
    auto Payload = Request.getString("paths");
    auto Jobs = Request.getInteger("jobs").value_or(0);
    if (!Payload || Jobs < 2 || Jobs > 8)
      return Error;
    auto Parsed = json::parse(*Payload);
    if (!Parsed) {
      consumeError(Parsed.takeError());
      return Error;
    }
    auto *Rows = Parsed->getAsArray();
    if (!Rows || Rows->empty() || Rows->size() > Limit)
      return Error;
    std::vector<PathCheck> Work;
    Work.reserve(Rows->size());
    for (const auto &Elt : *Rows) {
      auto *R = Elt.getAsArray();
      if (!R || R->size() != 3)
        return Error;
      auto F = (*R)[0].getAsString(), K = (*R)[1].getAsString(), H = (*R)[2].getAsString();
      if (!F || !K || !H || F->contains('\0') || !sys::path::is_absolute(*F) || K->empty() ||
          ((*K == "-" || *K == "d") ? !H->empty() : !hex(*H)))
        return Error;
      Work.push_back({*F, *K, *H});
    }
    const size_t Width = static_cast<size_t>(Jobs);
    size_t Failed[8];
    auto Check = [&](size_t Thread) {
      Failed[Thread] = Work.size();
      for (size_t I = Thread; I < Work.size(); I += Width) {
        auto &R = Work[I];
        Observation Item{R.Kind.str(), R.Hash.str()};
        if (!Inputs::check(R.Full, Item)) {
          Failed[Thread] = I;
          break;
        }
      }
    };
    std::vector<std::thread> Threads;
    for (size_t I = 1; I < Width; ++I)
      Threads.emplace_back(Check, I);
    Check(0);
    for (auto &Thread : Threads)
      Thread.join();
    auto At = *std::min_element(Failed, Failed + Width);
    return json::Object{{"ok", true}, {"checked", digest(*Payload)}, {"first_mismatch", static_cast<int64_t>(At)}};
  }
};
} // namespace uecling::sbp
