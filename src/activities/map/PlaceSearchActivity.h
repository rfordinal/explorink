#pragma once

#include <I18n.h>

#include <cstdint>
#include <memory>
#include <string>

#include "MapPlaceSearch.h"
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// Type a name, pick a place, and the map goes there (docs/place-search.md).
//
// Pushed over the map rather than replacing it: the map stays alive underneath,
// so its Bluetooth link and its fix survive the search. It returns a PlaceResult
// and draws nothing on the map itself.
//
// One screen, three states. The keyboard is an activity of its own, on top of
// this one while `Typing`:
//
//   Typing -> Searching -> Results -> (pick) back to the map
//      ^          |           |
//      +--- Back -+--- Back --+      Back on the keyboard leaves for the map
//
// The search runs in slices from loop(), so Back works while it reads the card.
class PlaceSearchActivity final : public Activity {
 public:
  struct Origin {
    bool valid = false;
    int32_t latE7 = 0;
    int32_t lonE7 = 0;
  };

  // `rootDir` must outlive the activity. `points` = search landmarks and useful
  // places as well as settlements (SETTINGS.mapPointsEnabled, the map's call).
  PlaceSearchActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const char* rootDir, Origin origin,
                      bool points);
  // Both in the .cpp: Engine is complete only there.
  ~PlaceSearchActivity() override;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  // Also what holds the full clock (preventThrottle()'s default). The map below
  // decides for itself whether the device may sleep under an open list.
  bool preventAutoSleep() override { return state_ == State::Searching; }

 private:
  // The files, the walk and the search: about 7.5 KB, held only while this screen
  // is up. Defined in the .cpp.
  struct Engine;

  enum class State : uint8_t { Typing, Searching, Results };
  // Why a Results screen has no rows.
  enum class Empty : uint8_t { NotFound, TooShort, NoMemory };

  void openKeyboard();
  void startSearch();
  void searchSlice();
  void chooseSelected();
  void cancel();
  int hitCount() const;
  std::string rowDetail(int index) const;

  const char* rootDir_;
  Origin origin_;
  bool points_;
  State state_ = State::Typing;
  Empty empty_ = Empty::NotFound;
  std::string query_;
  int selected_ = 0;
  uint32_t startedMs_ = 0;
  ButtonNavigator buttonNavigator_;
  std::unique_ptr<Engine> engine_;
};
