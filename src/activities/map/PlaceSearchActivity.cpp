#include "PlaceSearchActivity.h"

#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <iterator>
#include <utility>

#include "HalFileSource.h"
#include "MapActivity.h"
#include "MapCardWalk.h"
#include "MapPointQuery.h"
#include "MappedInputManager.h"
#include "PinGeo.h"
#include "activities/RenderLock.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

constexpr const char* kLogTag = "FIND";

// How long one loop() tick may read the card. The loop task outranks the render
// task, so the "Searching" frame is composed only in the 10 ms main.cpp sleeps
// after each tick: a longer slice, or skipLoopDelay(), keeps the keyboard on the
// glass for the whole search.
constexpr uint32_t kSliceMs = 40;

StrId settlementLabel(uint8_t rank) {
  switch (rank) {
    case 0:
      return StrId::STR_PLACE_CITY;
    case 1:
      return StrId::STR_PLACE_TOWN;
    case 2:
      return StrId::STR_PLACE_VILLAGE;
    case 3:
      // The tile gives a hamlet and a city district the same rank
      // (build_config.json, place_ranks), so the row cannot say which it is.
      return StrId::STR_PLACE_HAMLET_OR_DISTRICT;
    default:
      return StrId::STR_PLACE_OTHER;
  }
}

// Indexed by MapLandmarkCategory.
constexpr StrId kLandmarkLabels[] = {
    StrId::STR_PLACE_LANDMARK,  StrId::STR_PLACE_CASTLE,    StrId::STR_PLACE_MANOR,     StrId::STR_PLACE_CHURCH,
    StrId::STR_PLACE_MUSEUM,    StrId::STR_PLACE_VIEWPOINT, StrId::STR_PLACE_PEAK,      StrId::STR_PLACE_PASS,
    StrId::STR_PLACE_ROCK,      StrId::STR_PLACE_CAVE,      StrId::STR_PLACE_WATERFALL, StrId::STR_PLACE_TOWER,
    StrId::STR_PLACE_GUIDEPOST, StrId::STR_PLACE_LOCALITY,
};
static_assert(std::size(kLandmarkLabels) == kLandmarkCategoryCount, "one label per landmark category");

StrId hitLabel(const MapPlaceSearch::Hit& hit) {
  switch (hit.source) {
    case MapPlaceSearch::Source::Settlement:
      return settlementLabel(hit.rank);
    case MapPlaceSearch::Source::Landmark:
      return kLandmarkLabels[hit.category < kLandmarkCategoryCount ? hit.category : 0];
    case MapPlaceSearch::Source::Useful:
      return MapActivity::nearbyCategoryLabel(hit.category);
  }
  return StrId::STR_PLACE_LANDMARK;
}

}  // namespace

struct PlaceSearchActivity::Engine {
  MapCardWalk walk;
  WalkFileSource file{walk};
  MapPlaceSearch search{file};
  // A big file is read in steps; `inList` says it is a name list.
  bool inFile = false;
  bool inList = false;
  uint32_t lists = 0;
  // Where the time went, for the log line: finding files against reading them.
  uint32_t walkUs = 0;
  uint32_t walkSteps = 0;
};

PlaceSearchActivity::PlaceSearchActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const char* rootDir,
                                         Origin origin, bool points)
    : Activity("PlaceSearch", renderer, mappedInput), rootDir_(rootDir), origin_(origin), points_(points) {}

PlaceSearchActivity::~PlaceSearchActivity() = default;

void PlaceSearchActivity::onEnter() {
  Activity::onEnter();
  openKeyboard();
}

void PlaceSearchActivity::onExit() {
  Activity::onExit();
  engine_.reset();
}

void PlaceSearchActivity::openKeyboard() {
  {
    RenderLock lock;
    state_ = State::Typing;
    // The keyboard opens over the map with 23 kB left on a C3, and this is 7.5 of
    // them. render() stays off the engine while the state says Typing.
    engine_.reset();
  }
  startActivityForResult(std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_MAP_FIND_PLACE), query_,
                                                                 MapPlaceSearch::kMaxQueryBytes - 1, InputType::Text),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             cancel();
                             return;
                           }
                           query_ = std::get<KeyboardResult>(result.data).text;
                           startSearch();
                         });
}

void PlaceSearchActivity::startSearch() {
  // The render task draws the rows straight out of the engine, so nothing in it
  // may change while a Results frame could still be on its way. Once the state
  // says Searching, render() stays off it.
  RenderLock lock;
  selected_ = 0;
  state_ = State::Results;
  engine_ = makeUniqueNoThrow<Engine>();
  if (!engine_) {
    LOG_ERR(kLogTag, "OOM: search engine (%u bytes)", static_cast<unsigned>(sizeof(Engine)));
    empty_ = Empty::NoMemory;
    return;
  }

  MapPlaceSearch::Config config;
  config.query = query_.c_str();
  config.hasOrigin = origin_.valid;
  config.originLatE7 = origin_.latE7;
  config.originLonE7 = origin_.lonE7;
  if (!engine_->search.begin(config)) {
    empty_ = Empty::TooShort;
    return;
  }
  empty_ = Empty::NotFound;
  engine_->walk.begin(rootDir_, points_);
  startedMs_ = millis();
  state_ = State::Searching;
}

void PlaceSearchActivity::searchSlice() {
  const uint32_t sliceStart = millis();
  while (millis() - sliceStart < kSliceMs) {
    if (engine_->inFile) {
      const MapPlaceSearch::FileStep last = engine_->search.step();
      engine_->inFile = last == MapPlaceSearch::FileStep::More;
      if (engine_->inList && last == MapPlaceSearch::FileStep::Done) {
        uint32_t col = 0;
        uint32_t row = 0;
        if (engine_->search.listCell(col, row)) engine_->walk.cellIsListed(col, row);
        ++engine_->lists;
      }
      continue;
    }
    const uint32_t walkStart = micros();
    const MapCardWalk::Step step = engine_->walk.next();
    engine_->walkUs += micros() - walkStart;
    ++engine_->walkSteps;
    switch (step) {
      case MapCardWalk::Step::List:
        engine_->inList = true;
        engine_->inFile = engine_->search.beginList(engine_->walk.path());
        break;
      case MapCardWalk::Step::Tile:
        engine_->search.scanTile(engine_->walk.path());
        break;
      case MapCardWalk::Step::Shard:
        engine_->inList = false;
        engine_->inFile = engine_->search.beginShard(engine_->walk.path());
        break;
      case MapCardWalk::Step::Skipped:
        break;
      case MapCardWalk::Step::Done: {
        engine_->walk.end();
        const MapPlaceSearch& search = engine_->search;
        // Counts and time, never the query: this line goes out on USB to
        // whoever holds the cable.
        LOG_INF(kLogTag,
                "%u hits%s in %lu ms: %lu files (%lu failed), %lu names, %lu bytes, %lu lists, walk %lu ms over %lu "
                "entries",
                static_cast<unsigned>(search.hitCount()), search.truncated() ? " and more" : "",
                static_cast<unsigned long>(millis() - startedMs_), static_cast<unsigned long>(search.filesRead()),
                static_cast<unsigned long>(search.filesFailed()), static_cast<unsigned long>(search.namesRead()),
                static_cast<unsigned long>(search.bytesRead()), static_cast<unsigned long>(engine_->lists),
                static_cast<unsigned long>(engine_->walkUs / 1000), static_cast<unsigned long>(engine_->walkSteps));
        {
          RenderLock lock;
          state_ = State::Results;
        }
        requestUpdate();
        return;
      }
    }
  }
}

int PlaceSearchActivity::hitCount() const { return engine_ ? static_cast<int>(engine_->search.hitCount()) : 0; }

void PlaceSearchActivity::cancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}

void PlaceSearchActivity::chooseSelected() {
  if (selected_ < 0 || selected_ >= hitCount()) return;
  const MapPlaceSearch::Hit& hit = engine_->search.hit(static_cast<size_t>(selected_));
  PlaceResult place;
  place.latE7 = hit.latE7;
  place.lonE7 = hit.lonE7;
  // The one kind whose mark the map draws only when its category is switched on
  // (MapActivity::showFoundPlace()).
  if (hit.source == MapPlaceSearch::Source::Useful) place.usefulCategory = hit.category;
  setResult(std::move(place));
  finish();
}

void PlaceSearchActivity::loop() {
  Activity::loop();
  if (state_ == State::Typing) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // To the keyboard, with the name still in it: fixing one letter on four keys
    // beats typing the word again. Back from there is the way out.
    openKeyboard();
    return;
  }
  if (state_ == State::Searching) {
    searchSlice();
    return;
  }

  const int rows = hitCount();
  if (rows == 0) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) openKeyboard();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    chooseSelected();
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const int pageItems = GUI.getListPageItems(contentHeight, true);
  switch (handleListTouch(selected_, rows, contentTop, contentHeight, true)) {
    case ListTouchResult::Activated:
      chooseSelected();
      return;
    case ListTouchResult::Consumed:
      return;
    case ListTouchResult::None:
      break;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    selected_ = swipe == MappedInputManager::SwipeDir::Up
                    ? ButtonNavigator::nextPageIndex(selected_, rows, pageItems)
                    : ButtonNavigator::previousPageIndex(selected_, rows, pageItems);
    requestUpdate();
    return;
  }

  buttonNavigator_.onNextRelease([this, rows] {
    selected_ = ButtonNavigator::nextIndex(selected_, rows);
    requestUpdate();
  });
  buttonNavigator_.onPreviousRelease([this, rows] {
    selected_ = ButtonNavigator::previousIndex(selected_, rows);
    requestUpdate();
  });
  buttonNavigator_.onNextContinuous([this, rows, pageItems] {
    selected_ = ButtonNavigator::nextPageIndex(selected_, rows, pageItems);
    requestUpdate();
  });
  buttonNavigator_.onPreviousContinuous([this, rows, pageItems] {
    selected_ = ButtonNavigator::previousPageIndex(selected_, rows, pageItems);
    requestUpdate();
  });
}

std::string PlaceSearchActivity::rowDetail(int index) const {
  const MapPlaceSearch::Hit& hit = engine_->search.hit(static_cast<size_t>(index));
  const char* label = I18N.get(hitLabel(hit));
  // The same "there is a condition attached" mark the Useful places list prints.
  const char* flag =
      hit.source == MapPlaceSearch::Source::Useful && (hit.flags & kPointFlaggedOnMapMask) != 0 ? "? " : "";
  char line[96];
  if (hit.metres == MapPlaceSearch::kNoDistance) {
    snprintf(line, sizeof(line), "%s%s", flag, label);
  } else {
    char distance[16];
    PinGeo::formatDistance(hit.metres, distance, sizeof(distance));
    snprintf(line, sizeof(line), "%s%s, %s %s", flag, label, distance,
             MapPointQuery::sectorName(MapPointQuery::sector8(origin_.latE7, origin_.lonE7, hit.latE7, hit.lonE7)));
  }
  return line;
}

void PlaceSearchActivity::render(RenderLock&&) {
  // The keyboard is on top, or about to be.
  if (state_ == State::Typing) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight =
      renderer.getScreenHeight() - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const int rows = state_ == State::Results ? hitCount() : 0;

  char status[96];
  if (rows > 0 && engine_->search.truncated()) {
    snprintf(status, sizeof(status), tr(STR_FIND_MORE), rows);
  } else {
    snprintf(status, sizeof(status), "%s", query_.c_str());
  }

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_MAP_FIND_PLACE),
                 status);

  if (rows > 0) {
    GUI.drawList(
        renderer, Rect{0, contentTop, pageWidth, contentHeight}, rows, selected_,
        [this](int index) { return std::string(engine_->search.hit(static_cast<size_t>(index)).name); },
        [this](int index) { return rowDetail(index); });
  } else {
    StrId text = StrId::STR_FIND_SEARCHING;
    if (state_ == State::Results) {
      switch (empty_) {
        case Empty::NotFound:
          text = StrId::STR_FIND_NONE;
          break;
        case Empty::TooShort:
          text = StrId::STR_FIND_TOO_SHORT;
          break;
        case Empty::NoMemory:
          text = StrId::STR_FIND_NO_MEMORY;
          break;
      }
    }
    const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, contentTop + lineHeight, I18N.get(text), true,
                      EpdFontFamily::BOLD);
    // "Not found" here means "not on this card", and the rider has to know the
    // difference: the place exists, this card just does not know it.
    if (text == StrId::STR_FIND_NONE) {
      renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, contentTop + lineHeight * 2 + lineHeight / 2,
                        engine_ && engine_->lists > 0 ? tr(STR_FIND_NONE_HINT_LIST) : tr(STR_FIND_NONE_HINT), true);
    }
  }

  const char* confirm = rows > 0 ? tr(STR_SELECT) : (state_ == State::Results ? tr(STR_SEARCH) : "");
  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), confirm, rows > 0 ? tr(STR_DIR_UP) : "", rows > 0 ? tr(STR_DIR_DOWN) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
