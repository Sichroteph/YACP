#pragma once

#include <Epub/Page.h>
#include <I18n.h>

#include <memory>
#include <string>

#include "activities/Activity.h"
#include "util/Dictionary.h"
#include "vocabulary/VocabularyStore.h"

class EpubReaderActivity;

// Controller for dictionary lookup: renders the background page, runs the
// lookup against the active StarDict dictionary, and either opens
// DictionaryDefinitionActivity or displays a status popup (Looking up,
// Indexing, Not found, Error).
class DictionaryWordSelectActivity final : public Activity {
 public:
  DictionaryWordSelectActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const EpubReaderActivity& reader,
                               std::unique_ptr<Page> page, int marginLeft, int marginTop, std::string lookupText,
                               VocabularyContext vocabulary = {})
      : Activity("DictionaryWordSelect", renderer, mappedInput),
        reader(reader),
        page(std::move(page)),
        marginLeft(marginLeft),
        marginTop(marginTop),
        lookupText(std::move(lookupText)),
        vocabulary(std::move(vocabulary)) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool usesReaderColors() const override { return mappedInput.hasTouch(); }

 private:
  enum class Popup : uint8_t { None, Busy, NotFound, Error };

  void performLookup();

  const EpubReaderActivity& reader;  // The activity stack keeps the reader alive.
  std::unique_ptr<Page> page;
  const int marginLeft;
  const int marginTop;
  int fontId = 0;

  std::string lookupText;
  VocabularyContext vocabulary;
  bool lookupPending = false;
  Dictionary dict;
  const char* dictionaryName = nullptr;
  bool dictOpenAttempted = false;
  bool dictOpenOk = false;
  bool dictNeedsIndex = false;

  Popup popup = Popup::None;
  StrId popupMsg = StrId::STR_DICT_NOT_FOUND;
  unsigned long popupTime = 0;
};
