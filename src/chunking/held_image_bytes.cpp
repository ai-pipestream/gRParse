#include "held_image_bytes.h"

#include <set>
#include <stdexcept>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <google/protobuf/reflection.h>

namespace grparse::chunking {

namespace docv1 = ai::pipestream::document::v1;
namespace pb = google::protobuf;

namespace {

// The message type of a field's values; null for a field of scalars.
const pb::Descriptor* value_type(const pb::FieldDescriptor* field) {
  const pb::FieldDescriptor* leaf = field->is_map() ? field->message_type()->map_value() : field;
  return leaf->cpp_type() == pb::FieldDescriptor::CPPTYPE_MESSAGE ? leaf->message_type() : nullptr;
}

void collect_types(const pb::Descriptor* type, std::set<const pb::Descriptor*>* types) {
  if (!types->insert(type).second) return;
  for (int index = 0; index < type->field_count(); ++index) {
    if (const pb::Descriptor* value = value_type(type->field(index))) collect_types(value, types);
  }
}

// The message types of the Document contract that can have an ImageRef
// somewhere under them, ImageRef itself included. Worked out once, to a
// fixed point, so a type that nests itself is answered right.
const std::set<const pb::Descriptor*>& image_holders() {
  static const std::set<const pb::Descriptor*> holders = [] {
    std::set<const pb::Descriptor*> types;
    collect_types(docv1::Document::descriptor(), &types);
    std::set<const pb::Descriptor*> holds{docv1::ImageRef::descriptor()};
    for (bool grew = true; grew;) {
      grew = false;
      for (const pb::Descriptor* type : types) {
        if (holds.contains(type)) continue;
        for (int index = 0; index < type->field_count(); ++index) {
          const pb::Descriptor* value = value_type(type->field(index));
          if (value != nullptr && holds.contains(value)) {
            grew = holds.insert(type).second;
            break;
          }
        }
      }
    }
    return holds;
  }();
  return holders;
}

// Finds every ImageRef under a message by its descriptors, so a field the
// contract gains later is found without a change here. Subtrees whose
// message types cannot hold an ImageRef (the cell grids, the word lists)
// are not entered.
//
// Map fields are the exception: this protobuf's reflection walks no map in
// place, so the one map that holds images, Document.pages, is walked by its
// own accessor. Another such map would be passed over; the walk throws on
// one with entries, and unwalked_image_maps (the test's check) names it
// from the descriptors alone.
class ImageWalk {
 public:
  explicit ImageWalk(std::vector<docv1::ImageRef*>* found) : found_(found) {}

  void visit_document(docv1::Document* document) {
    visit(document);
    for (auto& [number, page] : *document->mutable_pages()) visit(&page);
  }

  // The map fields under `type`, other than Document.pages, whose values
  // can hold an ImageRef, by full name.
  void unwalked_maps(const pb::Descriptor* type, std::set<std::string>* names) {
    if (!listed_.insert(type).second) return;
    for (int index = 0; index < type->field_count(); ++index) {
      const pb::FieldDescriptor* field = type->field(index);
      const pb::Descriptor* value = value_type(field);
      if (value == nullptr) continue;
      if (field->is_map() && !walked_by_accessor(field) && can_hold(value)) {
        names->insert(std::string(field->full_name()));
      }
      unwalked_maps(value, names);
    }
  }

 private:
  static bool walked_by_accessor(const pb::FieldDescriptor* field) {
    return field->containing_type() == docv1::Document::descriptor() &&
           field->number() == docv1::Document::kPagesFieldNumber;
  }

  void visit(pb::Message* message) {
    if (message->GetDescriptor() == docv1::ImageRef::descriptor()) {
      found_->push_back(static_cast<docv1::ImageRef*>(message));
      return;
    }
    const pb::Reflection* reflection = message->GetReflection();
    std::vector<const pb::FieldDescriptor*> fields;
    reflection->ListFields(*message, &fields);
    for (const pb::FieldDescriptor* field : fields) {
      if (field->is_map()) {
        const pb::Descriptor* value = value_type(field);
        if (!walked_by_accessor(field) && value != nullptr && can_hold(value)) {
          throw std::logic_error(std::string(field->full_name()) +
                                 " holds images in a map held_image_bytes.cpp does not walk");
        }
      } else if (field->cpp_type() != pb::FieldDescriptor::CPPTYPE_MESSAGE ||
                 !can_hold(field->message_type())) {
        continue;
      } else if (field->is_repeated()) {
        const int size = reflection->FieldSize(*message, field);
        for (int index = 0; index < size; ++index) {
          visit(reflection->MutableRepeatedMessage(message, field, index));
        }
      } else {
        visit(reflection->MutableMessage(message, field));
      }
    }
  }

  static bool can_hold(const pb::Descriptor* type) { return image_holders().contains(type); }

  std::vector<docv1::ImageRef*>* found_;
  std::set<const pb::Descriptor*> listed_;
};

}  // namespace

HeldImageBytes::HeldImageBytes(docv1::Document* document) {
  std::vector<docv1::ImageRef*> images;
  ImageWalk(&images).visit_document(document);
  for (docv1::ImageRef* image : images) {
    if (!image->has_data()) continue;
    std::string data;
    data.swap(*image->mutable_data());
    image->clear_data();
    bytes_ += data.size();
    held_.emplace_back(image, std::move(data));
  }
}

HeldImageBytes::~HeldImageBytes() {
  for (auto& [image, data] : held_) image->set_data(std::move(data));
}

std::vector<std::string> HeldImageBytes::unwalked_image_maps() {
  std::set<std::string> names;
  ImageWalk(nullptr).unwalked_maps(docv1::Document::descriptor(), &names);
  return {names.begin(), names.end()};
}

}  // namespace grparse::chunking
