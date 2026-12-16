#include "Interfaces.h"
#include "StandardInterfaces.h"
#include <array>

namespace duck::standard {
LibrarySet usedLibraries(const Inputs &inputs, Target target) {
  std::array<LibrarySet, static_cast<size_t>(Tok::Count)> named{};

  for (const auto &info : libraries)
    for (const auto type : target == Target::Wasm64 ? info.webTypes : info.types) {
      if (type == Tok::Literal) break;

      const auto &name = TokenText(type).str();

      if (!inputs.containerNames.count(name) && !inputs.containerNames.count("#{" + name))
        named[static_cast<size_t>(type)] |= bit(info.id);
    }

  LibrarySet used = 0;

  for (const auto &source : inputs.sources)
    for (const auto &token : source.tokens)
      if (!token.string) used |= named[static_cast<size_t>(token.text.kind())];

  return used;
}

const char *interfaceText(Library library, Target target) {
  const auto &text = embedded[static_cast<size_t>(library)];
  return target == Target::Wasm64 ? text.web : text.native;
}

void addLibraries(Inputs &inputs, LibrarySet used, Target target) {
  for (const auto &info : libraries) {
    if (!(used & bit(info.id))) continue;

    const std::string name = info.name;

    if (target == Target::Wasm64 && info.webRefusal) throw std::runtime_error(name + " is not available for wasm64: " + info.webRefusal);

    const char *text = interfaceText(info.id, target);

    if (!text) throw std::runtime_error("this duckc was built without the " + name + " library");

    addInterface(inputs, text, "<standard " + name + ">");
  }
}
} // namespace duck::standard
