// SPDX-License-Identifier: Apache-2.0
#include "yunpin/snapshot_store.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <cassert>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

static_assert(yunpin::kMaxPrivateSnapshotEntries == 100000,
              "the reviewed personal vocabulary must fit in one snapshot");

void TestImporterFormatAndPinnedLongPhrase() {
  std::istringstream input(
      "phrase\tpinyin\tsource\tuse_count\tpinned\n"
      "云拼示例科技股份有限公司星河星云技术分公司\t"
      "yun pin shi li ke ji gu fen you xian gong si xing he xing "
      "yun ji shu fen gong si\tsogou_import\t32\ttrue\n"
      "云拼输入法\tyun pin shu ru fa\tcodex_history\t4\tfalse\n"
      "bad\tnot-a-syllable\ttext\t1\tfalse\n");

  auto parsed = yunpin::ParsePrivateSnapshot(input);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 2);
  assert(parsed.rejected_rows == 1);
  assert(parsed.entries.front().pinned);
  assert(parsed.entries.front().origin == yunpin::PhraseOrigin::kImported);

  yunpin::SnapshotStore store;
  store.Replace(std::move(parsed.entries));
  auto initials = store.Query("ypsl", 9);
  assert(initials.size() == 1);
  assert(initials.front().pinned);
  assert(initials.front().text ==
         "云拼示例科技股份有限公司星河星云技术分公司");
  auto exact = store.Query(
      "yunpinshilikejigufenyouxiangongsixinghexingyunjishufengongsi",
      2);
  assert(!exact.empty());
}

void TestHeaderAndLimitsAreClosedByDefault() {
  std::istringstream wrong("text\tpinyin\tcount\nhello\the llo\t1\n");
  auto parsed = yunpin::ParsePrivateSnapshot(wrong);
  assert(!parsed.header_valid);
  assert(parsed.entries.empty());

  std::istringstream malformed(
      "phrase\tpinyin\tsource\tuse_count\n"
      "missing-count\tmei wen ti\ttext\t0\n"
      "missing-pinyin\t\ttext\t2\n");
  parsed = yunpin::ParsePrivateSnapshot(malformed);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 0);
  assert(parsed.rejected_rows == 2);
}

void TestDuplicateSnapshotRowsAreRejectedBeforeIndexBuild() {
  std::istringstream duplicate(
      "phrase\tpinyin\tsource\tuse_count\n"
      "云拼输入法\tyun pin shu ru fa\ttext\t2\n"
      "云拼输入法\tyun pin shu ru fa\ttext\t3\n");
  const auto parsed = yunpin::ParsePrivateSnapshot(duplicate);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 1);
  assert(parsed.rejected_rows == 1);
}

void TestRecencyColumnIsParsedAndRanksAFirstUseImmediately() {
  std::istringstream input(
      "phrase\tpinyin\tsource\tuse_count\tpinned\n"
      "旧高频\tjing zhun\tsynced_learning@20000\t50\tfalse\n"
      "刚选一次\tjing zhun\tsynced_learning@21000\t1\tfalse\n"
      "坏日期\tjing zhun\tsynced_learning@bad\t9\tfalse\n");
  auto parsed = yunpin::ParsePrivateSnapshot(input);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 2);
  assert(parsed.rejected_rows == 1);
  assert(parsed.entries[0].last_used_day == 20000);
  assert(parsed.entries[1].last_used_day == 21000);

  yunpin::SnapshotStore store;
  store.Replace(std::move(parsed.entries));
  const auto candidates = store.Query("jingzhun", 2);
  assert(candidates.size() == 2);
  assert(candidates.front().text == "刚选一次");
}

void TestCorrectionScoreColumnPersistsExplicitFeedback() {
  std::istringstream input(
      "phrase\tpinyin\tsource\tuse_count\tpinned\tlast_used_day\tcorrection_score\n"
      "办公是\tban gong shi\tsynced_learning@21000\t5\tfalse\t21000\t-1\n"
      "办公室\tban gong shi\tsogou_import\t165\tfalse\t0\t1\n");
  auto parsed = yunpin::ParsePrivateSnapshot(input);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 2);
  assert(parsed.entries[0].correction_score == -1);
  assert(parsed.entries[1].correction_score == 1);

  yunpin::SnapshotStore store;
  store.Replace(std::move(parsed.entries));
  const auto candidates = store.Query("bangongshi", 2);
  assert(candidates.size() == 2);
  assert(candidates.front().text == "办公室");
}

void TestLegacyPersonalSpellingsStaySnapshotLocal() {
  std::ostringstream snapshot;
  snapshot << "phrase\tpinyin\tsource\tuse_count\n"
           << "synthetic-standard\tyun pin\tsogou_import\t2\n"
           << "synthetic-letter\tb chao\tsogou_import\t3\n"
           << "synthetic-three\tb c chao\tsogou_import\t4\n"
           << "synthetic-fuzzy\tz ao chao\tsogou_import\t5\n"
           << "synthetic-fiao\tfiao\tsogou_import\t6\n"
           << "synthetic-kei\tkei\tsogou_import\t7\n"
           << "synthetic-tei\ttei\tsogou_import\t8\n";
  std::string long_code;
  snapshot << "synthetic-long\t";
  for (std::size_t index = 0; index < 64; ++index) {
    if (index != 0) {
      snapshot << ' ';
    }
    snapshot << 'b';
    long_code.push_back('b');
  }
  snapshot << "\tsogou_import\t9\n"
           << "synthetic-one-letter\tb\tsogou_import\t10\n"
           << "synthetic-unknown\tzzq\tsogou_import\t11\n";
  std::istringstream compatible(snapshot.str());
  auto parsed = yunpin::ParsePrivateSnapshot(compatible);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == 8);
  assert(parsed.rejected_rows == 2);

  // Even if a caller opts into fuzzy aliases, a snapshot-legacy code can only
  // match its literal complete spelling.
  yunpin::PhraseIndex fuzzy_index(parsed.entries,
                                  yunpin::FuzzyConfig::Common());
  assert(fuzzy_index.Query("zhaochao", 2).empty());
  const auto fuzzy_literal = fuzzy_index.Query("zaochao", 2);
  assert(fuzzy_literal.size() == 1);
  assert(fuzzy_literal.front().text == "synthetic-fuzzy");
  assert(fuzzy_literal.front().match == yunpin::MatchKind::kExactFull);

  yunpin::SnapshotStore store;
  store.Replace(std::move(parsed.entries));
  assert(store.size() == 8);
  assert(!store.Query("yun", 2).empty());
  assert(!store.Query("yp", 2).empty());
  const auto letter = store.Query("bchao", 2);
  assert(letter.size() == 1);
  assert(letter.front().text == "synthetic-letter");
  assert(store.Query("bc", 2).empty());
  assert(store.Query("bcc", 2).empty());
  const auto three = store.Query("bcchao", 2);
  assert(three.size() == 1);
  assert(three.front().text == "synthetic-three");
  assert(three.front().match == yunpin::MatchKind::kExactFull);
  assert(store.Query("bb", 2).empty());
  assert(store.Query("bbb", 2).empty());
  assert(store.Query("b", 2).empty());
  const auto long_exact = store.Query(long_code, 2);
  assert(long_exact.size() == 1);
  assert(long_exact.front().text == "synthetic-long");
  assert(long_exact.front().match == yunpin::MatchKind::kExactFull);
  assert(store.Query("f", 2).empty());
  const auto legacy = store.Query("fiao", 2);
  assert(legacy.size() == 1);
  assert(legacy.front().text == "synthetic-fiao");

  // Compatibility is intentionally not a global Pinyin policy change.
  const yunpin::PinyinSegmenter segmenter;
  assert(!segmenter.IsSyllable("b"));
  assert(!segmenter.IsSyllable("fiao"));
  assert(!segmenter.IsSyllable("kei"));
  assert(!segmenter.IsSyllable("tei"));

  yunpin::PhraseEntry public_entry;
  public_entry.id = "synthetic-public";
  public_entry.text = "synthetic-public";
  public_entry.syllables = {"b", "chao"};
  public_entry.origin = yunpin::PhraseOrigin::kPublic;
  public_entry.use_count = 1;
  public_entry.private_exact_code_only = true;
  bool rejected_public_compatibility = false;
  try {
    const yunpin::PhraseIndex disallowed({std::move(public_entry)});
    (void)disallowed;
  } catch (const std::invalid_argument&) {
    rejected_public_compatibility = true;
  }
  assert(rejected_public_compatibility);

  yunpin::PhraseEntry one_letter_entry;
  one_letter_entry.id = "synthetic-private-one-letter";
  one_letter_entry.text = "synthetic-private-one-letter";
  one_letter_entry.syllables = {"b"};
  one_letter_entry.origin = yunpin::PhraseOrigin::kImported;
  one_letter_entry.use_count = 1;
  one_letter_entry.private_exact_code_only = true;
  bool rejected_one_letter_compatibility = false;
  try {
    const yunpin::PhraseIndex disallowed({std::move(one_letter_entry)});
    (void)disallowed;
  } catch (const std::invalid_argument&) {
    rejected_one_letter_compatibility = true;
  }
  assert(rejected_one_letter_compatibility);

  std::vector<yunpin::PhraseEntry> collisions;
  yunpin::PhraseEntry public_exact;
  public_exact.id = "synthetic-public-exact";
  public_exact.text = "synthetic-public-exact";
  public_exact.syllables = {"bei"};
  public_exact.origin = yunpin::PhraseOrigin::kPublic;
  public_exact.use_count = 100;
  collisions.push_back(std::move(public_exact));
  for (std::size_t index = 0; index < 3; ++index) {
    yunpin::PhraseEntry private_exact;
    private_exact.id = "synthetic-private-exact-" + std::to_string(index);
    private_exact.text = private_exact.id;
    private_exact.syllables = {"b", "e", "i"};
    private_exact.origin = yunpin::PhraseOrigin::kImported;
    private_exact.use_count = 3 - index;
    private_exact.private_exact_code_only = true;
    collisions.push_back(std::move(private_exact));
  }
  const yunpin::PhraseIndex collision_index(std::move(collisions));
  const auto collision = collision_index.Query("bei", 8);
  assert(collision.size() == 3);
  assert(collision[0].is_personal());
  assert(collision[1].is_personal());
  assert(!collision[2].is_personal());
  assert(std::count_if(collision.begin(), collision.end(),
                       [](const auto& candidate) {
                         return candidate.is_personal();
                       }) == 2);
}

void TestContactsFitBesideTheFullOrdinaryVocabulary() {
  constexpr std::size_t kRows = yunpin::kMaxPrivateSnapshotEntries;
  std::ostringstream snapshot;
  snapshot << "phrase\tpinyin\tsource\tuse_count\n";
  for (std::size_t index = 0; index < kRows; ++index) {
    snapshot << "synthetic-" << index << "\tyun pin\tsogou_import\t1\n";
  }
  snapshot << "synthetic-excess\tyun pin\tsogou_import\t1\n";
  snapshot << "synthetic-contact-at-capacity\tbo bo\tcontacts_v1\t1\n";
  std::istringstream input(snapshot.str());
  auto parsed = yunpin::ParsePrivateSnapshot(input);
  assert(parsed.header_valid);
  assert(parsed.accepted_rows == kRows + 1);
  assert(parsed.rejected_rows == 1);
  yunpin::SnapshotStore store;
  store.Replace(std::move(parsed.entries));
  assert(store.size() == kRows + 1);
  assert(store.Query("bobo", 2).size() == 1);
}

yunpin::PhraseEntry PinnedFixture(std::string id, std::string text,
                                  bool pinned, bool tombstoned = false) {
  yunpin::PhraseEntry entry;
  entry.id = std::move(id);
  entry.text = std::move(text);
  entry.syllables = {"yun", "pin"};
  entry.origin = yunpin::PhraseOrigin::kPersonal;
  entry.use_count = 1;
  entry.pinned = pinned;
  entry.tombstoned = tombstoned;
  return entry;
}

void TestPinnedTextIndexTracksWholeSnapshot() {
  yunpin::SnapshotStore store;
  assert(!store.HasPinned());
  assert(!store.IsPinnedText(""));

  std::vector<yunpin::PhraseEntry> entries;
  entries.push_back(PinnedFixture("one", "synthetic-pin-one", true));
  entries.push_back(PinnedFixture("two", "synthetic-pin-two", true));
  entries.push_back(PinnedFixture("three", "synthetic-pin-three", true));
  // Distinct dictionary entries can have the same text. Any live pinned row
  // makes that text pinned; a tombstoned pinned row does not.
  entries.push_back(PinnedFixture("duplicate", "synthetic-pin-three", false));
  entries.push_back(PinnedFixture("deleted", "synthetic-deleted", true, true));
  entries.push_back(PinnedFixture("normal", "synthetic-normal", false));
  store.Replace(entries);
  assert(store.HasPinned());
  assert(store.IsPinnedText("synthetic-pin-one"));
  assert(store.IsPinnedText("synthetic-pin-two"));
  assert(store.IsPinnedText("synthetic-pin-three"));
  assert(!store.IsPinnedText("synthetic-deleted"));
  assert(!store.IsPinnedText("synthetic-normal"));
  assert(!store.IsPinnedText("synthetic-pin"));
  assert(!store.IsPinnedText(""));
  assert(store.Query("yunpin", 99).size() == 2);

  // A failed index build must not publish either half of a new snapshot.
  auto invalid = entries;
  invalid.push_back(PinnedFixture("one", "synthetic-invalid", true));
  bool rejected = false;
  try {
    store.Replace(std::move(invalid));
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  assert(rejected);
  assert(store.IsPinnedText("synthetic-pin-three"));
  assert(!store.IsPinnedText("synthetic-invalid"));

  store.Replace({PinnedFixture("three", "synthetic-pin-three", false)});
  assert(!store.HasPinned());
  assert(!store.IsPinnedText("synthetic-pin-three"));
  assert(!store.IsPinnedText("synthetic-pin-one"));
  store.Replace({});
  assert(store.size() == 0);
  assert(!store.HasPinned());
}

void TestAtomicReplacementDuringQueries() {
  yunpin::SnapshotStore store;
  std::vector<yunpin::PhraseEntry> first{{
      "one", "云拼输入法", {"yun", "pin", "shu", "ru", "fa"},
      yunpin::PhraseOrigin::kPersonal, 4, 0, true, true, false}};
  store.Replace(first);

  std::thread reader([&store]() {
    for (int i = 0; i < 1000; ++i) {
      const auto result = store.Query("ypsr", 2);
      assert(result.size() <= 1);
    }
  });
  std::vector<yunpin::PhraseEntry> second{{
      "two", "云拼候选", {"yun", "pin", "hou", "xuan"},
      yunpin::PhraseOrigin::kHistory, 8, 0, true, true, false}};
  store.Replace(std::move(second));
  reader.join();
  assert(store.size() == 1);

  // Each published snapshot contains the sentinel, while the other pinned
  // text changes. Readers must never see an empty or partially built index.
  const std::vector<yunpin::PhraseEntry> first_snapshot{
      PinnedFixture("stable", "synthetic-stable", true),
      PinnedFixture("one", "synthetic-first", true)};
  const std::vector<yunpin::PhraseEntry> second_snapshot{
      PinnedFixture("stable", "synthetic-stable", true),
      PinnedFixture("two", "synthetic-second", true)};
  store.Replace(first_snapshot);
  std::thread pinned_reader([&store]() {
    for (int i = 0; i < 1000; ++i) {
      assert(store.HasPinned());
      assert(store.IsPinnedText("synthetic-stable"));
      assert(!store.IsPinnedText("synthetic-absent"));
    }
  });
  for (int i = 0; i < 30; ++i) {
    store.Replace(i % 2 ? first_snapshot : second_snapshot);
  }
  pinned_reader.join();
}

}  // namespace

int main() {
  TestImporterFormatAndPinnedLongPhrase();
  TestHeaderAndLimitsAreClosedByDefault();
  TestDuplicateSnapshotRowsAreRejectedBeforeIndexBuild();
  TestRecencyColumnIsParsedAndRanksAFirstUseImmediately();
  TestCorrectionScoreColumnPersistsExplicitFeedback();
  TestLegacyPersonalSpellingsStaySnapshotLocal();
  TestContactsFitBesideTheFullOrdinaryVocabulary();
  TestPinnedTextIndexTracksWholeSnapshot();
  TestAtomicReplacementDuringQueries();
  std::istringstream input(
      "phrase\tpinyin\tsource\tuse_count\tpinned\n"
      "synthetic-contact\tlv jia bing\tcontacts_v1\t1\tfalse\n"
      "synthetic-existing\tlv jia bing\tmanual\t1\tfalse\n"
      "synthetic-existing-backup\tlv jia bing\tmanual\t1\tfalse\n"
      "synthetic-other-contact\tbo bo\tcontacts_v1\t1\tfalse\n");
  auto parsed = yunpin::ParsePrivateSnapshot(input);
  assert(parsed.accepted_rows == 4);
  yunpin::SnapshotStore contacts;
  contacts.Replace(std::move(parsed.entries));
  const auto matches = contacts.Query("lvjiabing", 2);
  assert(matches.size() == 2 && matches[0].text == "synthetic-existing");
  assert(matches[1].origin == yunpin::PhraseOrigin::kContact);
  assert(contacts.Query("lvjiab", 2).size() == 2);
  assert(contacts.Query("bo", 2).empty());
  assert(contacts.Query("bb", 2).empty());
  assert(contacts.Query("bobo", 2).size() == 1);
  return 0;
}
