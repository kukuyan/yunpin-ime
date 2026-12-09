// SPDX-License-Identifier: Apache-2.0
#include "rime_yunpin_filter.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rime/candidate.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/dict/dictionary.h>
#include <rime/gear/translator_commons.h>
#include <rime/key_event.h>
#include <rime/language.h>
#include <rime/schema.h>
#include <rime/segmentation.h>
#include <rime/service.h>
#include <rime/translation.h>

#include "yunpin/native_selection_events.hpp"
#include "yunpin/replay_native.hpp"
#include "yunpin/snapshot_identity.hpp"

namespace rime {

// Load only the public translator's syllabary when a schema session starts.
// A private candidate can then carry the same Code/Language as an ordinary
// Rime Phrase without touching the user dictionary on the query path.
class YunPinPhraseLearning {
 public:
  explicit YunPinPhraseLearning(const Ticket& filter_ticket) {
    if (!filter_ticket.schema) return;
    Config* config = filter_ticket.schema->config();
    bool enabled = true;
    config->GetBool("translator/enable_user_dict", &enabled);
    if (!enabled) return;
    auto component = Dictionary::Require("dictionary");
    if (!component) return;
    Ticket ticket = filter_ticket;
    ticket.name_space = "translator";
    std::unique_ptr<Dictionary> dictionary(component->Create(ticket));
    if (!dictionary || !dictionary->Load() || !dictionary->primary_table())
      return;
    Syllabary syllabary;
    if (!dictionary->primary_table()->GetSyllabary(&syllabary) ||
        syllabary.empty() || syllabary.size() > 4096) return;
    for (std::size_t index = 0; index < syllabary.size(); ++index) {
      const std::string syllable = dictionary->primary_table()->GetSyllableById(
          static_cast<int>(index));
      if (syllable.empty() ||
          !syllables_.emplace(syllable, static_cast<int>(index)).second) {
        syllables_.clear();
        return;
      }
    }
    std::string name;
    if (!config->GetString("translator/user_dict", &name))
      name = Language::get_language_component(dictionary->name());
    if (!name.empty()) language_ = std::make_shared<Language>(name);
  }

  an<DictEntry> EntryFor(const yunpin::Candidate& candidate) const {
    auto entry = New<DictEntry>();
    entry->text = candidate.text;
    entry->comment = candidate.pinned ? "\xE2\x98\x85" : "";
    if (!language_ || candidate.syllables.empty()) return entry;
    for (const auto& syllable : candidate.syllables) {
      const auto found = syllables_.find(syllable);
      if (found == syllables_.end()) {
        entry->code.clear();
        return entry;
      }
      entry->code.push_back(found->second);
    }
    return entry;
  }

  std::shared_ptr<Language> language() const { return language_; }

 private:
  std::unordered_map<std::string, int> syllables_;
  std::shared_ptr<Language> language_;
};

namespace {

bool IsCjkIdeograph(std::uint32_t codepoint) noexcept {
  return (codepoint >= 0x3400 && codepoint <= 0x4dbf) ||
         (codepoint >= 0x4e00 && codepoint <= 0x9fff) ||
         (codepoint >= 0xf900 && codepoint <= 0xfaff) ||
         (codepoint >= 0x20000 && codepoint <= 0x2fa1f) ||
         (codepoint >= 0x30000 && codepoint <= 0x323af);
}

// Returns true only after validating the complete UTF-8 string. Malformed,
// overlong, surrogate and out-of-range encodings are kept as ordinary upstream
// data rather than guessed at or suppressed.
bool IsPureCjkAtLeast(std::string_view text,
                      std::size_t minimum_scalars) noexcept {
  std::size_t scalars = 0;
  bool pure_cjk = true;
  for (std::size_t offset = 0; offset < text.size();) {
    const unsigned char first = static_cast<unsigned char>(text[offset]);
    std::uint32_t codepoint = 0;
    std::size_t width = 0;
    std::uint32_t minimum = 0;
    if (first < 0x80) {
      codepoint = first;
      width = 1;
    } else if ((first & 0xe0) == 0xc0) {
      codepoint = first & 0x1f;
      width = 2;
      minimum = 0x80;
    } else if ((first & 0xf0) == 0xe0) {
      codepoint = first & 0x0f;
      width = 3;
      minimum = 0x800;
    } else if ((first & 0xf8) == 0xf0) {
      codepoint = first & 0x07;
      width = 4;
      minimum = 0x10000;
    } else {
      return false;
    }
    if (offset + width > text.size()) {
      return false;
    }
    for (std::size_t index = 1; index < width; ++index) {
      const unsigned char continuation =
          static_cast<unsigned char>(text[offset + index]);
      if ((continuation & 0xc0) != 0x80) {
        return false;
      }
      codepoint = (codepoint << 6) | (continuation & 0x3f);
    }
    if ((width > 1 && codepoint < minimum) || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
      return false;
    }
    pure_cjk = pure_cjk && IsCjkIdeograph(codepoint);
    ++scalars;
    offset += width;
  }
  return pure_cjk && scalars >= minimum_scalars;
}

bool IsShortNormalizedPinyin(std::string_view input) {
  const std::string normalized = yunpin::NormalizePinyin(input);
  return !normalized.empty() && normalized.size() <= 2;
}

yunpin::LearningContext LearningContextFor(const Context* context) {
  if (!context) {
    return yunpin::LearningContext::kPrivate;
  }
  // Learning is an explicit host capability, never an inference from the
  // absence of a password/private flag.  Until Squirrel/Weasel bridge a
  // trustworthy secure-field signal, this option remains false and both
  // learning and event publication fail closed.
  if (!context->get_option("yunpin_learning_allowed")) {
    return yunpin::LearningContext::kPrivate;
  }
  if (context->get_option("password_mode")) {
    return yunpin::LearningContext::kPassword;
  }
  if (context->get_option("yunpin_one_shot") ||
      context->get_option("one_shot_mode") ||
      context->get_option("one_time_input")) {
    return yunpin::LearningContext::kOneShot;
  }
  if (context->get_option("yunpin_private_mode") ||
      context->get_option("incognito_mode")) {
    return yunpin::LearningContext::kPrivate;
  }
  return yunpin::LearningContext::kNormal;
}

bool IsWordCandidateType(std::string_view type) noexcept {
  return type == "phrase" || type == "user_phrase" || type == "table" ||
         type == "user_table" || type == "completion";
}

using SessionRankingKey = std::pair<std::int32_t, std::uint64_t>;

class YunPinCandidate : public Phrase {
 public:
  YunPinCandidate(std::string id,
                  std::size_t start,
                  std::size_t end,
                  const yunpin::Candidate& candidate,
                  const std::shared_ptr<YunPinPhraseLearning>& learning)
      : YunPinCandidate(std::move(id), start, end, candidate,
                        learning->EntryFor(candidate), learning->language()) {}

  YunPinCandidate(std::string id,
                  std::size_t start,
                  std::size_t end,
                  const yunpin::Candidate& candidate,
                  const an<DictEntry>& entry,
                  std::shared_ptr<Language> language)
      : Phrase(entry->code.empty() ? nullptr : language.get(),
               "yunpin", start, end, entry),
        id_(std::move(id)),
        correction_score_(candidate.correction_score),
        pinned_(candidate.pinned),
        contact_(candidate.origin == yunpin::PhraseOrigin::kContact),
        synced_learning_(candidate.synced_learning),
        use_count_(candidate.use_count),
        language_owner_(std::move(language)) {}

  const std::string& id() const noexcept { return id_; }
  std::int32_t correction_score() const noexcept {
    return correction_score_;
  }
  bool pinned() const noexcept { return pinned_; }
  bool contact() const noexcept { return contact_; }
  bool synced_learning() const noexcept { return synced_learning_; }
  std::uint64_t use_count() const noexcept { return use_count_; }

 private:
  std::string id_;
  std::int32_t correction_score_{0};
  bool pinned_{false};
  bool contact_{false};
  bool synced_learning_{false};
  std::uint64_t use_count_{0};
  // Menus may outlive their filter. Phrase retains a raw language pointer.
  std::shared_ptr<Language> language_owner_;
};

bool IsLearnableCandidate(const an<Candidate>& candidate) {
  return candidate &&
         (IsWordCandidateType(candidate->type()) ||
          static_cast<bool>(As<YunPinCandidate>(candidate)));
}

// Ordering contract: bounded private phrases remain prominent, while a pinned
// phrase follows an available unpinned first candidate. Expression actions
// are deliberately not injected until a frontend can carry a typed, explicitly
// armed action without encoding it as ordinary commit text.
class YunPinMergedTranslation : public Translation {
 public:
  YunPinMergedTranslation(an<Translation> upstream,
                          std::vector<of<Candidate>> front,
                          bool suppress_long_cjk_upstream,
                          bool protect_long_corrections,
                          std::string replay_raw_input,
                          bool replay_allowed,
                          std::function<void(
                              const yunpin::ReplayComposition&)>
                              replay_observer,
                          std::function<SessionRankingKey(std::string_view)>
                              ranking_key,
                          const std::function<bool(std::string_view)>&
                              is_pinned_text)
      : upstream_(std::move(upstream)),
        front_(std::move(front)),
        suppress_long_cjk_upstream_(suppress_long_cjk_upstream),
        protect_long_corrections_(protect_long_corrections),
        replay_observer_(std::move(replay_observer)) {
    for (const auto& candidate : front_) {
      injected_text_.insert(candidate->text());
    }
    PrepareUpstreamWindow(ranking_key);
    AlignInjectedCandidatesWithUpstream();
    PromoteLearnedUpstream();
    PromoteMostRecentSelection(ranking_key);
    PreserveExactWordAheadOfContact();
    ReserveFirstCandidateForUnpinned(is_pinned_text);
    PublishReplayComposition(replay_raw_input, replay_allowed);
    RefreshExhausted();
  }

  bool Next() override {
    switch (SelectSource()) {
      case Source::kFront:
        ++front_cursor_;
        break;
      case Source::kWindow:
        ++window_cursor_;
        if (window_cursor_ == upstream_window_.size()) {
          SkipSuppressedUpstream();
        }
        break;
      case Source::kUpstream:
        upstream_->Next();
        SkipSuppressedUpstream();
        break;
      case Source::kNone:
        return false;
    }
    RefreshExhausted();
    return true;
  }

  an<Candidate> Peek() override {
    switch (SelectSource()) {
      case Source::kFront:
        return front_[front_cursor_];
      case Source::kWindow:
        return upstream_window_[window_cursor_];
      case Source::kUpstream:
        return upstream_->Peek();
      case Source::kNone:
        break;
    }
    return nullptr;
  }

 private:
  enum class Source { kFront, kWindow, kUpstream, kNone };

  void PublishReplayComposition(std::string_view raw_input,
                                bool replay_allowed) const noexcept {
    auto& producer = yunpin::GlobalReplayNativeProducer();
    if (!replay_allowed || !producer.enabled()) {
      return;
    }
    yunpin::ReplayComposition composition;
    yunpin::CopyReplayText(&composition.raw_input, raw_input);
    const std::string normalized = yunpin::NormalizePinyin(raw_input);
    yunpin::CopyReplayText(&composition.normalized_pinyin, normalized);
    composition.caret_byte = composition.raw_input.size;
    const auto append = [&](const an<Candidate>& candidate) {
      if (!candidate ||
          composition.candidate_count >= yunpin::kReplayCandidateLimit) {
        return;
      }
      auto& destination =
          composition.candidates[composition.candidate_count++];
      yunpin::CopyReplayText(&destination.text, candidate->text());
      destination.is_correction = candidate->is_correction();
      destination.highlighted = composition.candidate_count == 1;
      composition.exact_path_available =
          composition.exact_path_available || !destination.is_correction;
    };
    for (const auto& candidate : front_) {
      append(candidate);
    }
    for (const auto& candidate : upstream_window_) {
      append(candidate);
    }
    if (composition.candidate_count == 0 ||
        composition.candidates[0].text.size == 0) {
      return;
    }
    if (replay_observer_) {
      replay_observer_(composition);
    }
    yunpin::ReplayNativeEvent event;
    event.type = yunpin::ReplayEventType::kComposition;
    event.monotonic_us = yunpin::ReplayMonotonicMicros();
    event.utc_unix_us = yunpin::ReplayUtcUnixMicros();
    event.composition = composition;
    (void)producer.TryPush(event);
  }

  // Single decision point shared by Peek and Next so the two can never
  // disagree about which candidate is current.
  Source SelectSource() const {
    if (front_cursor_ < front_.size()) {
      return Source::kFront;
    }
    if (window_cursor_ < upstream_window_.size()) {
      return Source::kWindow;
    }
    if (upstream_ && !upstream_->exhausted()) {
      return Source::kUpstream;
    }
    return Source::kNone;
  }

  bool Suppressed(const an<Candidate>& candidate,
                  bool discard_long_correction) const {
    if (!candidate) {
      return false;
    }
    const bool duplicate = injected_text_.find(candidate->text()) !=
                           injected_text_.end();
    const bool overlong_short_input_prediction =
        suppress_long_cjk_upstream_ &&
        IsPureCjkAtLeast(candidate->text(), 3);
    const bool late_correction = discard_long_correction &&
                                 protect_long_corrections_ &&
                                 candidate->is_correction();
    return duplicate || overlong_short_input_prediction || late_correction;
  }

  void SkipSuppressedUpstream() {
    while (upstream_ && !upstream_->exhausted()) {
      const auto candidate = upstream_->Peek();
      if (!candidate || !Suppressed(candidate, true)) {
        break;
      }
      upstream_->Next();
    }
  }

  void PrepareUpstreamWindow(
      const std::function<SessionRankingKey(std::string_view)>& ranking_key) {
    constexpr std::size_t kCandidatePageSize = 8;
    const std::size_t window_limit =
        front_.size() < kCandidatePageSize
            ? kCandidatePageSize - front_.size()
            : 0;
    while (upstream_ && !upstream_->exhausted() &&
           upstream_window_.size() < window_limit) {
      const auto candidate = upstream_->Peek();
      if (!candidate) {
        break;
      }
      upstream_order_.emplace(candidate->text(), upstream_order_.size());
      // Keep native learning evidence before private-text de-duplication.
      // Suppression must neither revive long short-input predictions nor grow
      // the evidence list beyond one page; duplicate entries count toward it.
      if (upstream_evidence_.size() < kCandidatePageSize &&
          !(suppress_long_cjk_upstream_ &&
            IsPureCjkAtLeast(candidate->text(), 3))) {
        upstream_evidence_.push_back(candidate);
      }
      // Corrections inside the bounded first page are retained temporarily so
      // ProtectLongCorrections can choose at most one. Once this window has
      // been consumed, every later correction is dropped instead of leaking
      // onto another page.
      if (candidate &&
          injected_text_.find(candidate->text()) != injected_text_.end() &&
          std::find(upstream_injected_order_.begin(),
                    upstream_injected_order_.end(), candidate->text()) ==
              upstream_injected_order_.end()) {
        upstream_injected_order_.push_back(candidate->text());
      }
      if (!Suppressed(candidate, false)) {
        upstream_window_.push_back(candidate);
      }
      upstream_->Next();
    }
    std::stable_sort(
        upstream_window_.begin(), upstream_window_.end(),
        [&](const of<Candidate>& left, const of<Candidate>& right) {
          return ranking_key(left->text()) > ranking_key(right->text());
        });
    std::stable_sort(
        upstream_evidence_.begin(), upstream_evidence_.end(),
        [&](const of<Candidate>& left, const of<Candidate>& right) {
          return ranking_key(left->text()) > ranking_key(right->text());
        });
    ProtectLongCorrections();
    // ProtectLongCorrections can remove correction entries from the bounded
    // window. The translation would then stream later ordinary candidates
    // into the rest of the visible page as Next() advances. Preload those
    // exact replacements now so Replay Lab observes the same final first page
    // the user sees; keep their upstream order and discard late corrections.
    while (upstream_ && !upstream_->exhausted() &&
           upstream_window_.size() < window_limit) {
      const auto candidate = upstream_->Peek();
      if (!candidate) {
        break;
      }
      if (!Suppressed(candidate, true)) {
        upstream_window_.push_back(candidate);
      }
      upstream_->Next();
    }
    SkipSuppressedUpstream();
  }

  void AlignInjectedCandidatesWithUpstream() {
    // When every injected head candidate is also present in Rime's bounded
    // first page, Rime has the freshest durable userdb evidence. Preserve the
    // YunPin head slots but order those exact duplicates the same way instead
    // of letting an older immutable snapshot mask Rime's learned choice.
    if (front_.size() < 2 || upstream_injected_order_.size() < front_.size()) {
      return;
    }
    for (const auto& candidate : front_) {
      if (!candidate ||
          std::find(upstream_injected_order_.begin(),
                    upstream_injected_order_.end(), candidate->text()) ==
              upstream_injected_order_.end()) {
        return;
      }
    }
    std::stable_sort(
        front_.begin(), front_.end(),
        [&](const of<Candidate>& left, const of<Candidate>& right) {
          const auto left_yunpin = As<YunPinCandidate>(left);
          const auto right_yunpin = As<YunPinCandidate>(right);
          const bool left_pinned = left_yunpin && left_yunpin->pinned();
          const bool right_pinned = right_yunpin && right_yunpin->pinned();
          if (left_pinned != right_pinned) return left_pinned;
          const std::int32_t left_score =
              left_yunpin ? left_yunpin->correction_score() : 0;
          const std::int32_t right_score =
              right_yunpin ? right_yunpin->correction_score() : 0;
          if (left_score != right_score) {
            return left_score > right_score;
          }
          const auto left_order =
              std::find(upstream_injected_order_.begin(),
                        upstream_injected_order_.end(), left->text());
          const auto right_order =
              std::find(upstream_injected_order_.begin(),
                        upstream_injected_order_.end(), right->text());
          return left_order < right_order;
        });
  }

  void PromoteLearnedUpstream() {
    if (front_.empty() || upstream_evidence_.empty()) return;
    const auto injected = As<YunPinCandidate>(front_.front());
    if (!injected || injected->pinned() || injected->correction_score() > 0)
      return;
    const auto injected_order = upstream_order_.find(injected->text());
    // When Rime directly ranks an exact learned phrase ahead of the injected
    // phrase, its local learning must not be hidden by a stale snapshot.
    // When a remote overlay has no local userdb copy, compare actual commit
    // counts only for the synchronized projection. An imported baseline is
    // never displaced using this fallback. Equal counts do not prove a global
    // last choice; explicit pins and correction feedback retain priority.
    const auto learned = std::find_if(
        upstream_evidence_.begin(), upstream_evidence_.end(),
        [&](const of<Candidate>& candidate) {
          const auto phrase = As<Phrase>(
              Candidate::GetGenuineCandidate(candidate));
          const auto order = upstream_order_.find(candidate->text());
          const bool native_precedes =
              injected_order != upstream_order_.end() &&
              order != upstream_order_.end() &&
              order->second < injected_order->second;
          const bool comparable_counts =
              injected_order == upstream_order_.end() && phrase &&
              injected->synced_learning() && phrase->entry().commit_count > 0 &&
              static_cast<std::uint64_t>(phrase->entry().commit_count) >=
                  injected->use_count();
          return phrase && phrase->type() == "user_phrase" &&
                 phrase->language() && injected->language() &&
                 *phrase->language() == *injected->language() &&
                 phrase->is_exact_match() && !phrase->code().empty() &&
                 !candidate->is_correction() &&
                 (native_precedes || comparable_counts) &&
                 candidate->start() == injected->start() &&
                 candidate->end() == injected->end();
        });
    if (learned != upstream_evidence_.end()) {
      const auto same_text = [&](const of<Candidate>& candidate) {
        return candidate->text() == (*learned)->text();
      };
      const auto duplicate = std::find_if(front_.begin(), front_.end(), same_text);
      // Preserve an injected candidate's pin, annotation and learning identity
      // when its native duplicate supplies the evidence for moving it forward.
      const auto promoted = duplicate == front_.end() ? *learned : *duplicate;
      if (duplicate != front_.end()) front_.erase(duplicate);
      upstream_window_.erase(
          std::remove_if(upstream_window_.begin(), upstream_window_.end(), same_text),
          upstream_window_.end());
      front_.insert(front_.begin(), promoted);
    }
  }

  void PromoteMostRecentSelection(
      const std::function<SessionRankingKey(std::string_view)>& ranking_key) {
    const auto key_for = [&](const of<Candidate>& candidate) {
      return candidate ? ranking_key(candidate->text()) : SessionRankingKey{};
    };
    std::stable_sort(front_.begin(), front_.end(),
                     [&](const of<Candidate>& left,
                         const of<Candidate>& right) {
                       const auto left_private = As<YunPinCandidate>(left);
                       const auto right_private = As<YunPinCandidate>(right);
                       const bool left_pinned =
                           left_private && left_private->pinned();
                       const bool right_pinned =
                           right_private && right_private->pinned();
                       if (left_pinned != right_pinned) return left_pinned;
                       return key_for(left) > key_for(right);
                     });

    if (upstream_window_.empty()) {
      return;
    }
    const auto pinned_front = front_.empty()
        ? an<YunPinCandidate>() : As<YunPinCandidate>(front_.front());
    if (pinned_front && pinned_front->pinned()) return;
    const SessionRankingKey front_key =
        front_.empty() ? SessionRankingKey{} : key_for(front_.front());
    const SessionRankingKey upstream_key = key_for(upstream_window_.front());
    if (upstream_key > front_key && upstream_key != SessionRankingKey{}) {
      front_.insert(front_.begin(), upstream_window_.front());
      upstream_window_.erase(upstream_window_.begin());
    }
  }

  void PreserveExactWordAheadOfContact() {
    if (front_.empty() || upstream_evidence_.empty() || upstream_window_.empty())
      return;
    const auto contact = As<YunPinCandidate>(front_.front());
    const auto& ordinary = upstream_evidence_.front();
    if (!contact || !contact->contact() ||
        ordinary != upstream_window_.front() || ordinary->is_correction())
      return;
    const auto word = As<Phrase>(Candidate::GetGenuineCandidate(ordinary));
    if (word && IsWordCandidateType(word->type()) && word->is_exact_match() &&
        ordinary->start() == contact->start() && ordinary->end() == contact->end()) {
      front_.insert(front_.begin(), ordinary);
      upstream_window_.erase(upstream_window_.begin());
    }
  }

  void ReserveFirstCandidateForUnpinned(
      const std::function<bool(std::string_view)>& is_pinned_text) {
    const auto pinned = [&](const of<Candidate>& candidate) {
      if (!candidate) return false;
      const auto personal = As<YunPinCandidate>(candidate);
      return (personal && personal->pinned()) ||
             (is_pinned_text && is_pinned_text(candidate->text()));
    };
    const auto first = !front_.empty() ? front_.front()
                     : !upstream_window_.empty() ? upstream_window_.front()
                                                 : of<Candidate>();
    if (!pinned(first)) return;

    // Preserve the prior order of all other candidates. Non-pinned private
    // entries already precede the upstream window under the existing rules.
    const auto unpinned = std::find_if(
        front_.begin(), front_.end(), [&](const of<Candidate>& candidate) {
          return candidate && !candidate->is_correction() &&
                 !pinned(candidate);
        });
    if (unpinned != front_.end()) {
      std::rotate(front_.begin(), unpinned, unpinned + 1);
      return;
    }

    const auto ordinary = std::find_if(
        upstream_window_.begin(), upstream_window_.end(),
        [&](const of<Candidate>& candidate) {
          return candidate && !candidate->is_correction() && !pinned(candidate);
        });
    if (ordinary != upstream_window_.end()) {
      front_.insert(front_.begin(), *ordinary);
      upstream_window_.erase(ordinary);
      return;
    }
    // A page full of pinned choices may hide a later ordinary candidate.
    // Inspect at most one additional page and retain the existing order of
    // all skipped candidates. Never read personal data in a private context.
    constexpr std::size_t kAdditionalCandidateLimit = 8;
    for (std::size_t checked = 0; upstream_ && !upstream_->exhausted() &&
                                  checked < kAdditionalCandidateLimit;
         ++checked) {
      const auto candidate = upstream_->Peek();
      if (!candidate) break;
      upstream_->Next();
      SkipSuppressedUpstream();
      if (!candidate->is_correction() && !pinned(candidate)) {
        front_.insert(front_.begin(), candidate);
        return;
      }
      if (!candidate->is_correction() || !protect_long_corrections_)
        upstream_window_.push_back(candidate);
    }
    // If there is no ordinary candidate, retain the pinned phrase as a usable
    // fallback; do not promote an automatic correction into the first slot.
  }

  void ProtectLongCorrections() {
    if (!protect_long_corrections_ || upstream_window_.empty()) {
      return;
    }

    const auto first_ordinary = std::find_if(
        upstream_window_.begin(), upstream_window_.end(),
        [](const of<Candidate>& candidate) {
          return candidate && !candidate->is_correction();
        });
    if (first_ordinary == upstream_window_.end()) {
      // With no ordinary evidence in the bounded page, fail closed. A later
      // ordinary upstream candidate can still stream through, but an
      // automatic correction never becomes the only visible choice.
      upstream_window_.erase(
          std::remove_if(upstream_window_.begin(), upstream_window_.end(),
                         [](const of<Candidate>& candidate) {
                           return candidate && candidate->is_correction();
                         }),
          upstream_window_.end());
      return;
    }

    std::vector<of<Candidate>> ordered;
    ordered.reserve(upstream_window_.size());
    of<Candidate> selected_correction;
    for (const auto& candidate : upstream_window_) {
      if (candidate && candidate->is_correction()) {
        if (!selected_correction) {
          selected_correction = candidate;
        }
      } else if (candidate) {
        ordered.push_back(candidate);
      }
    }

    // One ordinary candidate must always precede recovery. With no private
    // head the correction can be total rank #2; with one private head it can
    // be total rank #3. Two private candidates leave no safe #2/#3 slot, so
    // correction stays hidden. Every other correction is discarded rather
    // than moved to a later page.
    if (selected_correction && front_.size() < 2 && !ordered.empty()) {
      ordered.insert(ordered.begin() + 1, selected_correction);
    }
    upstream_window_ = std::move(ordered);
  }

  void RefreshExhausted() { set_exhausted(SelectSource() == Source::kNone); }

  an<Translation> upstream_;
  std::vector<of<Candidate>> front_;
  std::vector<of<Candidate>> upstream_window_;
  std::vector<of<Candidate>> upstream_evidence_;
  std::vector<std::string> upstream_injected_order_;
  std::unordered_map<std::string, std::size_t> upstream_order_;
  std::set<std::string> injected_text_;
  std::size_t front_cursor_{0};
  std::size_t window_cursor_{0};
  bool suppress_long_cjk_upstream_{false};
  bool protect_long_corrections_{false};
  std::function<void(const yunpin::ReplayComposition&)> replay_observer_;
};

bool IsSafeRelativePath(const std::string& path) {
  if (path.empty() || path.front() == '/' || path.front() == '\\' ||
      path.find(':') != std::string::npos) {
    return false;
  }
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t slash = path.find_first_of("/\\", start);
    const std::string part =
        path.substr(start, slash == std::string::npos ? std::string::npos
                                                      : slash - start);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return true;
}

}  // namespace

// Session-owned callback target.  Notifier slots carry only weak references,
// so neither a stale signal nor a filtered translation can call through a
// destroyed YunPinFilter.  The state itself stays alive for an already-running
// callback and is released immediately afterwards.
class YunPinSessionLearningBridge {
 public:
  explicit YunPinSessionLearningBridge(bool learning_enabled)
      : learning_enabled_(learning_enabled) {}

  void RememberReplayComposition(
      const yunpin::ReplayComposition& composition) noexcept {
    replay_composition_ = composition;
    replay_composition_available_ = true;
  }

  void OnCommit(Context* context) {
    if (!context ||
        LearningContextFor(context) != yunpin::LearningContext::kNormal) {
      BreakAdjacency();
      return;
    }

    const auto& composition = context->composition();
    const std::string& input = context->input();
    if (composition.empty() || composition.size() > 2) {
      BreakAdjacency();
      return;
    }
    const Segment& segment = composition.front();
    if (composition.size() == 2) {
      const Segment& placeholder = composition.back();
      if (placeholder.start != input.size() ||
          placeholder.end != input.size() ||
          placeholder.GetSelectedCandidate()) {
        BreakAdjacency();
        return;
      }
    }
    const auto candidate = segment.GetSelectedCandidate();
    const auto genuine = candidate ? Candidate::GetGenuineCandidate(candidate)
                                   : an<Candidate>();
    if (!candidate || segment.status < Segment::kSelected ||
        segment.start != 0 || segment.end != input.size() ||
        candidate->start() != 0 || candidate->end() != input.size() ||
        !genuine ||
        context->GetCommitText() != candidate->text()) {
      BreakAdjacency();
      return;
    }

    const std::string normalized = yunpin::NormalizePinyin(input);
    PublishReplayCommit(input, normalized, genuine);
    if (!learning_enabled_ || !IsLearnableCandidate(genuine)) {
      learning_.BreakAdjacency();
      return;
    }
    const yunpin::SessionLearningUpdate learning_update =
        learning_.ObserveCommitDetailed(yunpin::SessionCommit{
            candidate->text(), normalized,
            yunpin::LearningContext::kNormal});
    if (learning_update.recorded) {
      // Best effort only.  A full/busy queue never delays or rolls back local
      // in-process learning.
      try {
        (void)yunpin::NativeSelectionEventQueue::Instance().TryPublish(
            candidate->text(), normalized, learning_update.date_bucket);
        if (learning_update.correction.has_value()) {
          const yunpin::SessionCorrection& correction =
              *learning_update.correction;
          (void)yunpin::NativeSelectionEventQueue::Instance()
              .TryPublishCorrection(correction.corrected_from_phrase,
                                    correction.replacement_phrase,
                                    correction.pinyin,
                                    correction.date_bucket);
        }
      } catch (...) {
        // Constructing the process-local queue may allocate on its first use.
        // A resource failure must drop the sync event, never terminate the IME.
      }
    }
  }

  void OnContextUpdate(Context* context) {
    PublishReplayEdit(context);
    if (learning_enabled_) {
      learning_.ObserveComposition(
          context ? std::string_view(context->input()) : std::string_view(),
          LearningContextFor(context));
    }
  }

  void OnUnhandledKey(Context* context, const KeyEvent& key_event) {
    if (!learning_enabled_) {
      return;
    }
    const bool unmodified_backspace =
        key_event.modifier() == 0 && key_event.keycode() == XK_BackSpace;
    learning_.ObserveUnhandledKey(unmodified_backspace,
                                  LearningContextFor(context));
  }

  void BreakAdjacency() {
    if (learning_enabled_) {
      learning_.BreakAdjacency();
    }
    replay_previous_input_ = {};
    replay_previous_allowed_ = false;
    replay_composition_ = {};
    replay_composition_available_ = false;
  }

  [[nodiscard]] std::int32_t CorrectionScore(
      std::string_view pinyin, std::string_view phrase) const {
    return learning_enabled_ ? learning_.CorrectionScore(pinyin, phrase) : 0;
  }

  [[nodiscard]] std::uint64_t SelectionOrder(
      std::string_view pinyin, std::string_view phrase) const {
    return learning_enabled_ ? learning_.SelectionOrder(pinyin, phrase) : 0;
  }

  [[nodiscard]] std::vector<yunpin::HabitStat> QueryHabits(
      const yunpin::HabitQuery& query) const {
    return learning_enabled_ ? learning_.QueryHabits(query)
                             : std::vector<yunpin::HabitStat>();
  }

 private:
  void PublishReplayCommit(std::string_view input,
                           std::string_view normalized,
                           const an<Candidate>& candidate) noexcept {
    auto& producer = yunpin::GlobalReplayNativeProducer();
    if (!producer.enabled() || !candidate) {
      replay_previous_input_ = {};
      replay_previous_allowed_ = false;
      return;
    }
    yunpin::ReplayComposition composition = replay_composition_;
    if (!replay_composition_available_ ||
        composition.raw_input.view() != input ||
        composition.normalized_pinyin.view() != normalized) {
      composition = {};
      yunpin::CopyReplayText(&composition.raw_input, input);
      yunpin::CopyReplayText(&composition.normalized_pinyin, normalized);
      composition.caret_byte = composition.raw_input.size;
      composition.candidate_count = 1;
      yunpin::CopyReplayText(&composition.candidates[0].text,
                             candidate->text());
      composition.candidates[0].is_correction = candidate->is_correction();
      composition.candidates[0].highlighted = true;
      composition.exact_path_available = !candidate->is_correction();
    }

    std::uint8_t selection_rank = 0;
    for (std::size_t index = 0; index < composition.candidate_count; ++index) {
      const bool selected =
          composition.candidates[index].text.view() == candidate->text();
      composition.candidates[index].highlighted = selected;
      if (selected) {
        selection_rank = static_cast<std::uint8_t>(index + 1);
      }
    }
    const auto now_monotonic = yunpin::ReplayMonotonicMicros();
    const auto now_utc = yunpin::ReplayUtcUnixMicros();
    if (selection_rank != 0) {
      yunpin::ReplayNativeEvent selection;
      selection.type = yunpin::ReplayEventType::kSelect;
      selection.monotonic_us = now_monotonic;
      selection.utc_unix_us = now_utc;
      selection.composition = composition;
      selection.selection_rank = selection_rank;
      yunpin::CopyReplayText(&selection.selection_text, candidate->text());
      (void)producer.TryPush(selection);
    }
    yunpin::ReplayNativeEvent commit;
    commit.type = yunpin::ReplayEventType::kCommit;
    commit.monotonic_us = now_monotonic + 1;
    commit.utc_unix_us = now_utc;
    commit.composition = composition;
    yunpin::CopyReplayText(&commit.final_text, candidate->text());
    (void)producer.TryPush(commit);
    replay_previous_input_ = {};
    replay_previous_allowed_ = false;
    replay_composition_ = {};
    replay_composition_available_ = false;
  }

  void PublishReplayEdit(Context* context) noexcept {
    auto& producer = yunpin::GlobalReplayNativeProducer();
    const bool allowed = context && producer.enabled() &&
                         LearningContextFor(context) ==
                             yunpin::LearningContext::kNormal;
    const std::string_view current =
        context ? std::string_view(context->input()) : std::string_view();
    if (allowed && replay_previous_allowed_ &&
        current.size() < replay_previous_input_.size) {
      const std::size_t difference =
          static_cast<std::size_t>(replay_previous_input_.size) -
          current.size();
      yunpin::ReplayNativeEvent edit;
      edit.type = yunpin::ReplayEventType::kBackspace;
      edit.monotonic_us = yunpin::ReplayMonotonicMicros();
      edit.utc_unix_us = yunpin::ReplayUtcUnixMicros();
      if (replay_composition_available_) {
        edit.composition = replay_composition_;
      }
      edit.edit_count = static_cast<std::uint32_t>(
          std::min<std::size_t>(difference, 1024));
      (void)producer.TryPush(edit);
    }
    replay_previous_input_ = {};
    replay_previous_allowed_ = allowed && !current.empty();
    if (replay_previous_allowed_) {
      yunpin::CopyReplayText(&replay_previous_input_, current);
    }
  }

  yunpin::SessionLearning learning_;
  yunpin::ReplayInputText replay_previous_input_;
  yunpin::ReplayComposition replay_composition_;
  bool learning_enabled_{false};
  bool replay_previous_allowed_{false};
  bool replay_composition_available_{false};
};

YunPinFilter::YunPinFilter(const Ticket& ticket) : Filter(ticket) {
  if (ticket.schema) {
    Config* config = ticket.schema->config();
    config->GetString(name_space_ + "/tag", &tag_);
    config->GetString(name_space_ + "/snapshot", &snapshot_path_);
    config->GetBool(name_space_ + "/enabled", &enabled_);
    config->GetBool(name_space_ + "/short_input_guard", &short_input_guard_);
    config->GetBool(name_space_ + "/long_correction_guard",
                    &long_correction_guard_);
    config->GetBool(name_space_ + "/session_learning",
                    &session_learning_enabled_);
    int configured_limit = static_cast<int>(max_candidates_);
    if (config->GetInt(name_space_ + "/max_candidates", &configured_limit)) {
      max_candidates_ = static_cast<std::size_t>(
          std::clamp(configured_limit, 0, 2));
    }
    int configured_min_chars =
        static_cast<int>(long_correction_min_chars_);
    if (config->GetInt(name_space_ + "/long_correction_min_chars",
                       &configured_min_chars)) {
      long_correction_min_chars_ = static_cast<std::size_t>(
          std::clamp(configured_min_chars, 6, 64));
    }
  }
  phrase_learning_ = std::make_shared<YunPinPhraseLearning>(ticket);
#if defined(__APPLE__)
  if (engine_ && engine_->context())
    engine_->context()->set_property("yunpin_snapshot_applied_digest", "");
#endif
  if (enabled_ && max_candidates_ > 0) {
    private_ready_ = LoadSnapshot(snapshot_path_);
  }
  // The schema is loaded before a Squirrel/Weasel host can set per-session
  // options and Replay Lab can be started after the IME session already
  // exists. Attach an inert bridge to every host session. Learning keeps its
  // schema gate, while replay callbacks stay dormant until the explicit lab
  // watcher enables the producer. Every callback still fails closed through
  // LearningContextFor until the reviewed host supplies
  // yunpin_learning_allowed.
  if (engine_ && engine_->context()) {
    session_learning_ = std::make_shared<YunPinSessionLearningBridge>(
        enabled_ || session_learning_enabled_);
    const std::weak_ptr<YunPinSessionLearningBridge> weak_learning =
        session_learning_;
    Context* context = engine_->context();
    commit_connection_ = context->commit_notifier().connect(
        [weak_learning](Context* ctx) {
          if (const auto learning = weak_learning.lock()) {
            learning->OnCommit(ctx);
          }
        });
    update_connection_ = context->update_notifier().connect(
        [weak_learning](Context* ctx) {
          if (const auto learning = weak_learning.lock()) {
            learning->OnContextUpdate(ctx);
          }
        });
    unhandled_key_connection_ = context->unhandled_key_notifier().connect(
        [weak_learning](Context* ctx, const KeyEvent& key) {
          if (const auto learning = weak_learning.lock()) {
            learning->OnUnhandledKey(ctx, key);
          }
        });
    option_update_connection_ = context->option_update_notifier().connect(
        [weak_learning](Context*, const string&) {
          if (const auto learning = weak_learning.lock()) {
            learning->BreakAdjacency();
          }
        });
    delete_connection_ = context->delete_notifier().connect(
        [weak_learning](Context*) {
          if (const auto learning = weak_learning.lock()) {
            learning->BreakAdjacency();
          }
        });
  }
}

YunPinFilter::~YunPinFilter() {
  DisconnectLearningNotifiers();
  session_learning_.reset();
}

void YunPinFilter::DisconnectLearningNotifiers() noexcept {
  commit_connection_.disconnect();
  update_connection_.disconnect();
  unhandled_key_connection_.disconnect();
  option_update_connection_.disconnect();
  delete_connection_.disconnect();
}

bool YunPinFilter::Active() const {
  return enabled_ || short_input_guard_ || long_correction_guard_ ||
         session_learning_enabled_ ||
         yunpin::GlobalReplayNativeProducer().enabled();
}

bool YunPinFilter::LoadSnapshot(const std::string& relative_path) {
#if defined(__APPLE__)
  if (engine_ && engine_->context())
    engine_->context()->set_property("yunpin_snapshot_applied_digest", "");
#endif
  if (!IsSafeRelativePath(relative_path)) {
    LOG(ERROR) << "yunpin snapshot path must be a safe relative path";
    return false;
  }
  const path snapshot =
      Service::instance().deployer().user_data_dir / relative_path;
  std::ifstream input(snapshot.string(), std::ios::in | std::ios::binary);
  if (!input) {
    LOG(INFO) << "yunpin private snapshot is not present; private injection "
                 "disabled";
    return false;
  }
  // Preserve the exact byte identity consumed by the parser. This happens
  // only when a filter/session is constructed, not on the per-key path.
#if defined(__APPLE__)
  std::string contents;
  std::array<char, 8192> buffer{};
  while (input) {
    input.read(buffer.data(), buffer.size());
    contents.append(buffer.data(), static_cast<std::size_t>(input.gcount()));
    if (contents.size() > 64U * 1024U * 1024U) {
      LOG(ERROR) << "yunpin private snapshot exceeds the bounded load size";
      return false;
    }
  }
  if (!input.eof())
    return false;
  std::istringstream parsed(contents);
  auto result = yunpin::ParsePrivateSnapshot(parsed);
#else
  auto result = yunpin::ParsePrivateSnapshot(input);
#endif
  if (!result.header_valid) {
    LOG(ERROR) << "yunpin private snapshot has an invalid header";
    return false;
  }
  store_.Replace(std::move(result.entries));
#if defined(__APPLE__)
  if (result.rejected_rows == 0 && engine_ && engine_->context()) {
    // Published strictly after Replace() builds and switches the real index.
    // Empty snapshots are valid applications of deletion; size==0 is not a
    // failure receipt. No private digest enters a log or OS notification.
    engine_->context()->set_property(
        "yunpin_snapshot_applied_digest", yunpin::SnapshotContentDigest(contents));
  }
#endif
  LOG(INFO) << "yunpin private snapshot loaded: " << result.accepted_rows
            << " accepted, " << result.rejected_rows << " rejected";
  return store_.size() > 0;
}

// This filter does three things with three different data sensitivities, and
// they need three different gates:
//
//   A. write personal data -- session learning and native event publication.
//      Gated on LearningContextFor() == kNormal, which requires the positive
//      yunpin_learning_allowed host capability. Unchanged.
//   B. read personal data  -- private snapshot injection and the
//      session-learning ranking signal. Same gate as A: putting a personal
//      phrase in the candidate window of a context the host cannot vouch for
//      is itself a disclosure, so reading stays as strict as writing.
//   C. public data only    -- the short-input and long-correction ordering
//      guards. These never touch the snapshot or the learning state. They only
//      reorder and bound candidates the upstream translator already produced,
//      all of which are public dictionary data the user can already see.
//
// All three used to share this one gate. A password/private/one-shot context --
// or any host that did not supply the capability -- therefore also disabled C,
// conflating "may not see the user's words" with "may not order public
// candidates sensibly". Those are unrelated, so C is now unconditional and only
// A and B consult this predicate.
bool YunPinFilter::PersonalDataAllowed() const {
  const Context* context = engine_ ? engine_->context() : nullptr;
  return LearningContextFor(context) == yunpin::LearningContext::kNormal;
}

std::vector<yunpin::HabitStat> YunPinFilter::QueryHabits(
    const yunpin::HabitQuery& query) const {
  return session_learning_ ? session_learning_->QueryHabits(query)
                           : std::vector<yunpin::HabitStat>();
}

bool YunPinFilter::AppliesToSegment(Segment* segment) {
  active_input_.clear();
  active_personal_data_allowed_ = false;
  // The privacy context no longer decides whether the filter runs at all; it
  // decides only what the filter may read. Tier C still applies here.
  if (!Active() || segment == nullptr || !segment->HasTag(tag_) || !engine_ ||
      !engine_->context()) {
    return false;
  }
  const std::string& input = engine_->context()->input();
  if (segment->end > input.size() || segment->start >= segment->end) {
    return false;
  }
  active_start_ = segment->start;
  active_end_ = segment->end;
  active_input_ = input.substr(active_start_, active_end_ - active_start_);
  active_personal_data_allowed_ = PersonalDataAllowed();
  return !active_input_.empty();
}

an<Translation> YunPinFilter::Apply(an<Translation> translation,
                                    CandidateList* candidates) {
  (void)candidates;
  if (active_input_.empty()) {
    return translation;
  }
  // Private phrases remain near the head; max_candidates_ bounds their count.
  const bool suppress_long_cjk_upstream =
      short_input_guard_ && IsShortNormalizedPinyin(active_input_);
  const std::string normalized = yunpin::NormalizePinyin(active_input_);
  const bool protect_long_corrections =
      long_correction_guard_ &&
      normalized.size() >= long_correction_min_chars_;
  std::vector<of<Candidate>> front;
  // Tier B: reading the private snapshot needs the same permission as writing.
  if (enabled_ && private_ready_ && active_personal_data_allowed_) {
    const auto matches = store_.Query(active_input_, max_candidates_);
    front.reserve(matches.size());
    std::set<std::string> seen;
    for (const auto& match : matches) {
      if (!seen.insert(match.text).second) {
        continue;
      }
      front.push_back(New<YunPinCandidate>(match.id, active_start_,
                                           active_end_, match,
                                           phrase_learning_));
    }
  }

  // Tier B: the session ranking signal is derived from what the user selected,
  // so it is only consulted where reading personal data is permitted.
  const bool rank_by_session =
      active_personal_data_allowed_ &&
      (enabled_ || session_learning_enabled_) && session_learning_ &&
      !normalized.empty();
  const bool replay_capture =
      active_personal_data_allowed_ &&
      yunpin::GlobalReplayNativeProducer().enabled();
  const bool check_pinned_text = enabled_ && max_candidates_ > 0 && private_ready_ &&
                                 active_personal_data_allowed_ &&
                                 store_.HasPinned();
  if (front.empty() && !suppress_long_cjk_upstream &&
      !protect_long_corrections && !rank_by_session && !replay_capture &&
      !check_pinned_text) {
    return translation;
  }
  const auto ranking_key =
      [weak_learning = rank_by_session
                           ? std::weak_ptr<YunPinSessionLearningBridge>(
                                 session_learning_)
                           : std::weak_ptr<YunPinSessionLearningBridge>(),
       normalized](std::string_view text) {
        const auto learning = weak_learning.lock();
        return learning && !normalized.empty()
                   ? SessionRankingKey{
                         learning->CorrectionScore(normalized, text),
                         learning->SelectionOrder(normalized, text)}
                   : SessionRankingKey{};
      };
  const auto replay_observer =
      [weak_learning = std::weak_ptr<YunPinSessionLearningBridge>(
           session_learning_)](const yunpin::ReplayComposition& composition) {
        if (const auto learning = weak_learning.lock()) {
          learning->RememberReplayComposition(composition);
        }
      };
  const std::function<bool(std::string_view)> is_pinned_text =
      check_pinned_text
          ? std::function<bool(std::string_view)>(
                [this](std::string_view text) { return store_.IsPinnedText(text); })
          : std::function<bool(std::string_view)>();
  return New<YunPinMergedTranslation>(std::move(translation), std::move(front),
                                      suppress_long_cjk_upstream,
                                      protect_long_corrections,
                                      active_input_,
                                      active_personal_data_allowed_,
                                      replay_observer,
                                      ranking_key, is_pinned_text);
}

}  // namespace rime
