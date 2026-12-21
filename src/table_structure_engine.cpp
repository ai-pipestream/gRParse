#include "grparse/table_structure_engine.h"

#include <span>
#include <iterator>
#include <fstream>
#include <vector>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "grparse_inference_model.h"
#include "grparse_session_ep.h"
#include "levelzero/table_gpu.h"
#ifdef GRPARSE_TABLE_LEVEL_ZERO
#include "level_zero_model.h"
#endif

namespace grparse {
namespace {

// Model geometry and normalization mirror RapidTable's PPTableStructurer for
// the slanet-plus export, the reference this implementation is golden-tested
// against.  The export runs its decode loop inside the graph: one pass emits
// per-step structure token probabilities and cell corner boxes.
constexpr int kInputSize = 488;
// Reference preprocessing applies these to the image's channel order as
// loaded (BGR); replicated verbatim so goldens match.
constexpr std::array<float, 3> kMean = {0.485F, 0.456F, 0.406F};
constexpr std::array<float, 3> kStd = {0.229F, 0.224F, 0.225F};

bool starts_with(const std::string& value, const char* prefix) {
  return value.starts_with(prefix);
}

int parse_span(const std::string& token) {
  // Tokens look like ` colspan="12"`; the number sits between the quotes.
  const size_t open = token.find('"');
  const size_t close = token.rfind('"');
  if (open == std::string::npos || close <= open + 1) return 1;
  const std::string_view digits =
      std::string_view(token).substr(open + 1, close - open - 1);
  if (digits.front() == '-') return 1;
  int value = 1;
  const char* const begin = digits.data();
  const char* const end = begin + digits.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec == std::errc::result_out_of_range) {
    const bool all_digits = std::all_of(digits.begin(), digits.end(), [](char letter) {
      return letter >= '0' && letter <= '9';
    });
    return all_digits ? 20 : 1;
  }
  if (ec != std::errc{} || ptr != end) return 1;
  // The vocabulary tops out at 20; anything else is a decode artifact.
  return std::clamp(value, 1, 20);
}

bool is_cell_open(const std::string& token) {
  return token == "<td" || token == "<td>" || token == "<td></td>";
}

}  // namespace

TableStructure structure_from_tokens(const std::vector<std::string>& tokens,
                                     const std::vector<AxisAlignedBox>& cell_boxes) {
  TableStructure out;
  std::vector<std::vector<bool>> occupied;
  int row = -1;
  size_t box_index = 0;
  bool in_cell = false;
  bool in_thead = false;
  int col_span = 1;
  int row_span = 1;

  const auto place_cell = [&](int cspan, int rspan) {
    if (row < 0) row = 0;  // tolerate a missing leading <tr>
    if (static_cast<size_t>(row) >= occupied.size()) occupied.resize(static_cast<size_t>(row) + 1);
    const auto is_free = [&](size_t r, size_t c) {
      return r >= occupied.size() || c >= occupied[r].size() || !occupied[r][c];
    };
    size_t col = 0;
    for (; col < 1000; ++col) {
      bool fits = true;
      for (size_t offset = 0; offset < static_cast<size_t>(cspan); ++offset) {
        if (!is_free(static_cast<size_t>(row), col + offset)) {
          fits = false;
          break;
        }
      }
      if (fits) break;
    }
    const size_t needed_rows = static_cast<size_t>(row) + static_cast<size_t>(rspan);
    if (occupied.size() < needed_rows) occupied.resize(needed_rows);
    for (size_t r = static_cast<size_t>(row); r < needed_rows; ++r) {
      if (occupied[r].size() < col + static_cast<size_t>(cspan)) {
        occupied[r].resize(col + static_cast<size_t>(cspan), false);
      }
      for (size_t c = col; c < col + static_cast<size_t>(cspan); ++c) occupied[r][c] = true;
    }
    StructuredCell cell;
    cell.row = row;
    cell.col = static_cast<int>(col);
    cell.row_span = rspan;
    cell.col_span = cspan;
    cell.header = in_thead;
    if (box_index < cell_boxes.size()) {
      const AxisAlignedBox& box = cell_boxes[box_index];
      cell.left = box.left;
      cell.top = box.top;
      cell.right = box.right;
      cell.bottom = box.bottom;
    }
    ++box_index;
    out.cells.push_back(cell);
  };

  for (const std::string& token : tokens) {
    if (token == "<thead>") {
      in_thead = true;
    } else if (token == "</thead>") {
      in_thead = false;
    } else if (token == "<tr>") {
      ++row;
    } else if (token == "<td></td>") {
      place_cell(1, 1);
    } else if (token == "<td" || token == "<td>") {
      in_cell = true;
      col_span = 1;
      row_span = 1;
    } else if (in_cell && starts_with(token, " colspan=")) {
      col_span = parse_span(token);
    } else if (in_cell && starts_with(token, " rowspan=")) {
      row_span = parse_span(token);
    } else if (in_cell && token == "</td>") {
      place_cell(col_span, row_span);
      in_cell = false;
    }
    // ">", <tbody> wrappers, </tr>, and <table> framing carry no placement
    // information.
  }

  out.rows = static_cast<int>(occupied.size());
  size_t widest = 0;
  for (const auto& columns : occupied) widest = std::max(widest, columns.size());
  out.cols = static_cast<int>(widest);
  return out;
}

class TableStructureEngine::Impl {
 public:
  explicit Impl(const std::filesystem::path& model_path)
      : env_(ORT_LOGGING_LEVEL_ERROR, "grparse-table-structure") {
    if (!std::filesystem::exists(model_path)) {
      throw std::runtime_error("Table structure model is missing: " + model_path.string());
    }
    const OrtEp ep = ort_ep_selection().ep;
    const bool split = (native_tensorrt_build() && ep == OrtEp::kCuda) || ep == OrtEp::kOpenVino;
    const std::string characters =
        split ? load_split_model(model_path) : load_released_model(model_path);
    std::istringstream lines(characters);
    std::string line;
    while (std::getline(lines, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) vocab_.push_back(line);
    }
    // Reference merge_no_span_structure: plain cells become one token.
    if (std::ranges::find(vocab_, "<td></td>") == vocab_.end()) {
      vocab_.push_back("<td></td>");
    }
    std::erase(vocab_, "<td>");
    vocab_.insert(vocab_.begin(), "sos");
    vocab_.push_back("eos");
  }

  // Neither TensorRT nor OpenVINO can import the released model: its decoder
  // is one ONNX Loop whose carried tensors grow each step.  The same network
  // runs split (scripts/split_slanet.py): the encoder once per crop, then on
  // TensorRT one fixed-shape step per token (decode_split), and under an
  // OpenVINO selection natively on the Intel GPU through Level Zero
  // (src/levelzero/), encoder and decoder alike, every step of a table in
  // one launch.  A missing file fails startup, naming the script.
  // Returns the token vocabulary, one token per line.
  std::string load_split_model(const std::filesystem::path& model_path) {
    const auto directory = model_path.parent_path();
    const auto encoder_path = directory / "slanet_plus_encoder.onnx";
    const auto step_path = directory / "slanet_plus_step.onnx";
    const auto vocab_path = directory / "slanet_plus.vocab";
    for (const auto& derived : {encoder_path, step_path, vocab_path}) {
      if (std::filesystem::is_regular_file(derived)) continue;
      throw std::runtime_error("Table structure file is missing: " + derived.string() +
                               " (scripts/fetch-models.sh derives it from slanet_plus.onnx)");
    }
    if (ort_ep_selection().ep == OrtEp::kOpenVino) {
      level_zero_ = level_zero_model(directory, &level_zero_placements_);
      encoder_runs_ = &model_run_counter("table structure encoder");
      decoder_runs_ = &model_run_counter("table structure decoder");
    } else {
      encoder_ = make_inference_model(ModelSpec{encoder_path, "table structure encoder",
                                                OrtPrecision::kFloat32, kIntraOpProcessDefault, {}});
      step_ = make_inference_model(ModelSpec{step_path, "table structure decoder",
                                             OrtPrecision::kFloat32, kIntraOpProcessDefault, {}});
    }
    std::ifstream vocab_file(vocab_path);
    return std::string(std::istreambuf_iterator<char>(vocab_file), std::istreambuf_iterator<char>());
  }

  // The process's Level Zero table structure on the selection's OpenVINO
  // GPU: GPU is Level Zero GPU 0, GPU.<n> GPU n.  Any other device, or a
  // build without it, refuses the model.  The encoder's and the decoder's
  // placements go to `placements`, held for as long as this engine is.
  static levelzero::TableStructureGpu* level_zero_model(const std::filesystem::path& directory,
                                                        std::vector<PlacementHandle>* placements) {
    const std::string device = ort_ep_selection().openvino_device;
    const int index = openvino_gpu_index(device);
    if (index < 0) {
      throw ep_refusal("table structure", directory,
                       "it runs natively on an Intel GPU; GRPARSE_OPENVINO_DEVICE is " + device);
    }
#ifdef GRPARSE_TABLE_LEVEL_ZERO
    levelzero::TableStructureGpu* model = nullptr;
    DeviceIdentity identity;
    try {
      model = &levelzero::TableStructureGpu::shared(directory, index);
      identity = level_zero_identity(index);
    } catch (const std::exception& error) {
      throw ep_refusal("table structure", directory, error.what());
    }
    placements->push_back(record_level_zero_placement("table structure encoder", identity));
    placements->push_back(record_level_zero_placement("table structure decoder", identity));
    return model;
#else
    (void)placements;
    throw ep_refusal("table structure", directory,
                     "this build carries no Level Zero table structure (GRPARSE_TABLE_LEVEL_ZERO)");
#endif
  }

  // ONNX Runtime: the same provider decision point as the other models.
  // Returns the token vocabulary, which rides in the model metadata, one
  // token per line, exactly as the reference reads it.
  std::string load_released_model(const std::filesystem::path& model_path) {
    session_ = make_session(env_, model_path, "table structure", OrtPrecision::kProviderDefault,
                            kIntraOpProcessDefault, &session_placement_);
    session_runs_ = &model_run_counter("table structure");
    Ort::AllocatorWithDefaultOptions allocator;
    input_name_ = session_.GetInputNameAllocated(0, allocator).get();
    if (session_.GetOutputCount() != 2) {
      throw std::runtime_error("Table structure model has an unexpected output count");
    }
    for (size_t index = 0; index < 2; ++index) {
      output_names_.push_back(session_.GetOutputNameAllocated(index, allocator).get());
    }
    for (const auto& name : output_names_) output_name_pointers_.push_back(name.c_str());
    Ort::ModelMetadata metadata = session_.GetModelMetadata();
    const auto stored = metadata.LookupCustomMetadataMapAllocated("character", allocator);
    if (stored == nullptr) {
      throw std::runtime_error("Table structure model metadata lacks its token vocabulary");
    }
    return stored.get();
  }

  TableStructure recognize(const cv::Mat& crop) {
    const auto batch = recognize(std::vector<cv::Mat>{crop});
    return batch.front();
  }

  std::vector<TableStructure> recognize(const std::vector<cv::Mat>& crops) {
    std::vector<TableStructure> out;
    if (crops.empty()) return out;
    const size_t cap = std::max<size_t>(1, ocr_batch_size());
    out.reserve(crops.size());
    for (size_t offset = 0; offset < crops.size(); offset += cap) {
      const size_t count = std::min(cap, crops.size() - offset);
      auto chunk = recognize_chunk(crops, offset, count);
      out.insert(out.end(), std::make_move_iterator(chunk.begin()),
                 std::make_move_iterator(chunk.end()));
    }
    return out;
  }

  std::vector<TableStructure> recognize_chunk(const std::vector<cv::Mat>& crops, size_t offset,
                                              size_t count) {
    // The first inference on a fresh session compiles the provider's kernels;
    // serialize it process-wide (see grparse_session_ep.h).
    std::optional<OvCompileGate> compile_gate;
    if (!warmed_) compile_gate.emplace();

    const size_t plane = static_cast<size_t>(kInputSize) * kInputSize;
    std::vector<float> tensor(count * 3 * plane, 0.0F);
    std::vector<int> widths(count);
    std::vector<int> heights(count);
    std::vector<float> ratios(count);
    for (size_t index = 0; index < count; ++index) {
      const cv::Mat& crop = crops[offset + index];
      if (crop.empty() || crop.type() != CV_8UC3) {
        throw std::invalid_argument("Table structure expects a non-empty BGR crop");
      }
      widths[index] = crop.cols;
      heights[index] = crop.rows;
      preprocess_crop(crop, tensor.data() + index * 3 * plane, &ratios[index]);
    }

    std::vector<TableStructure> out;
    out.reserve(count);
    // The split encoder and the Level Zero path are compiled for batch 1
    // ([1,3,488,488]); the released ONNX graph has a free batch dimension.
    if (level_zero_ != nullptr || encoder_ != nullptr || count == 1) {
      for (size_t index = 0; index < count; ++index) {
        std::vector<float> crop_tensor(tensor.begin() + static_cast<std::ptrdiff_t>(index * 3 * plane),
                                       tensor.begin() + static_cast<std::ptrdiff_t>((index + 1) * 3 * plane));
        std::vector<float> box_values;
        std::vector<float> prob_values;
        if (level_zero_ != nullptr) {
          decode_level_zero(crop_tensor, &box_values, &prob_values);
        } else if (encoder_ != nullptr) {
          decode_split(crop_tensor, &box_values, &prob_values);
        } else {
          run_session(crop_tensor, 1, &box_values, &prob_values);
        }
        out.push_back(decode_structure(box_values, prob_values, widths[index], heights[index],
                                       ratios[index]));
      }
    } else {
      std::vector<float> box_values;
      std::vector<float> prob_values;
      run_session(tensor, static_cast<int64_t>(count), &box_values, &prob_values);
      const auto vocab_size = static_cast<int64_t>(vocab_.size());
      const int64_t steps =
          static_cast<int64_t>(prob_values.size()) / (static_cast<int64_t>(count) * vocab_size);
      for (size_t index = 0; index < count; ++index) {
        const size_t box_off = index * static_cast<size_t>(steps) * 8;
        const size_t prob_off = index * static_cast<size_t>(steps) * static_cast<size_t>(vocab_size);
        std::vector<float> row_boxes(box_values.begin() + static_cast<std::ptrdiff_t>(box_off),
                                     box_values.begin() + static_cast<std::ptrdiff_t>(box_off + static_cast<size_t>(steps) * 8));
        std::vector<float> row_probs(
            prob_values.begin() + static_cast<std::ptrdiff_t>(prob_off),
            prob_values.begin() + static_cast<std::ptrdiff_t>(prob_off + static_cast<size_t>(steps) * static_cast<size_t>(vocab_size)));
        out.push_back(decode_structure(row_boxes, row_probs, widths[index], heights[index],
                                       ratios[index]));
      }
    }
    warmed_ = true;
    return out;
  }

  void preprocess_crop(const cv::Mat& crop, float* tensor, float* ratio_out) {
    const int height = crop.rows;
    const int width = crop.cols;
    // Preprocess: longest side to 488 (aspect preserved, truncating like the
    // reference), normalize, zero-pad to 488x488 top-left, HWC -> CHW.
    const float ratio =
        static_cast<float>(kInputSize) / static_cast<float>(std::max(height, width));
    *ratio_out = ratio;
    const int resize_h = std::max(1, static_cast<int>(static_cast<float>(height) * ratio));
    const int resize_w = std::max(1, static_cast<int>(static_cast<float>(width) * ratio));
    cv::Mat resized;
    cv::resize(crop, resized, cv::Size(resize_w, resize_h));

    const size_t plane = static_cast<size_t>(kInputSize) * kInputSize;
    for (int row = 0; row < resize_h; ++row) {
      const cv::Vec3b* pixels = resized.ptr<cv::Vec3b>(row);
      for (int column = 0; column < resize_w; ++column) {
        const size_t offset = static_cast<size_t>(row) * kInputSize + column;
        for (int channel = 0; channel < 3; ++channel) {
          tensor[plane * static_cast<size_t>(channel) + offset] =
              (static_cast<float>(pixels[column][channel]) / 255.0F - kMean[channel]) /
              kStd[channel];
        }
      }
    }
  }

  TableStructure decode_structure(const std::vector<float>& box_values,
                                  const std::vector<float>& prob_values, int width, int height,
                                  float ratio) {
    const auto vocab_size = static_cast<int64_t>(vocab_.size());
    const float* boxes = box_values.data();
    const float* probs = prob_values.data();
    const int64_t steps = static_cast<int64_t>(prob_values.size()) / vocab_size;
    const size_t eos_index = vocab_.size() - 1;

    // Reference rescale for slanet-plus: normalized corners scale by the
    // original crop size, then by the pad-to-square ratio.
    const float rescale_w =
        static_cast<float>(kInputSize) / (static_cast<float>(width) * ratio);
    const float rescale_h =
        static_cast<float>(kInputSize) / (static_cast<float>(height) * ratio);

    std::vector<std::string> tokens;
    std::vector<AxisAlignedBox> cell_boxes;
    double score_total = 0.0;
    size_t score_count = 0;
    bool reached_eos = false;
    for (int64_t step = 0; step < steps; ++step) {
      const float* step_probs = probs + step * vocab_size;
      int64_t best = 0;
      for (int64_t index = 1; index < vocab_size; ++index) {
        if (step_probs[index] > step_probs[best]) best = index;
      }
      if (step > 0 && static_cast<size_t>(best) == eos_index) {
        reached_eos = true;
        break;
      }
      if (best == 0 || static_cast<size_t>(best) == eos_index) continue;  // sos/eos
      const std::string& token = vocab_[static_cast<size_t>(best)];
      if (is_cell_open(token)) {
        const float* corners = boxes + step * 8;
        float min_x = corners[0] * static_cast<float>(width) * rescale_w;
        float max_x = min_x;
        float min_y = corners[1] * static_cast<float>(height) * rescale_h;
        float max_y = min_y;
        for (int point = 1; point < 4; ++point) {
          const float x = corners[point * 2] * static_cast<float>(width) * rescale_w;
          const float y = corners[point * 2 + 1] * static_cast<float>(height) * rescale_h;
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_y = std::min(min_y, y);
          max_y = std::max(max_y, y);
        }
        AxisAlignedBox box;
        box.left = std::clamp(static_cast<int>(std::lround(min_x)), 0, width);
        box.top = std::clamp(static_cast<int>(std::lround(min_y)), 0, height);
        box.right = std::clamp(static_cast<int>(std::lround(max_x)), 0, width);
        box.bottom = std::clamp(static_cast<int>(std::lround(max_y)), 0, height);
        cell_boxes.push_back(box);
      }
      tokens.push_back(token);
      score_total += step_probs[best];
      ++score_count;
    }

    TableStructure structure = structure_from_tokens(tokens, cell_boxes);
    structure.score =
        score_count == 0 ? 0.0F : static_cast<float>(score_total / static_cast<double>(score_count));
    structure.truncated = !reached_eos;
    return structure;
  }

  // The released model: one ONNX Runtime run, outputs (cell corner boxes
  // [N, S, 8], token probs [N, S, vocab]), identified by trailing dimension
  // instead of declaration order.
  void run_session(std::vector<float>& tensor, int64_t batch, std::vector<float>* boxes,
                   std::vector<float>* probs) {
    const std::array<int64_t, 4> input_shape = {batch, 3, kInputSize, kInputSize};
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value input = Ort::Value::CreateTensor<float>(memory, tensor.data(), tensor.size(),
                                                       input_shape.data(), input_shape.size());
    const char* input_names[] = {input_name_.c_str()};
    auto outputs = session_.Run(Ort::RunOptions{nullptr}, input_names, &input, 1,
                                output_name_pointers_.data(), output_name_pointers_.size());
    session_runs_->fetch_add(1, std::memory_order_relaxed);
    const auto shape_of = [&](size_t index) {
      return outputs[index].GetTensorTypeAndShapeInfo().GetShape();
    };
    size_t box_output = 0;
    size_t prob_output = 1;
    if (shape_of(0).back() != 8) std::swap(box_output, prob_output);
    const auto box_shape = shape_of(box_output);
    const auto prob_shape = shape_of(prob_output);
    if (box_shape.size() < 3 || prob_shape.size() < 3 || box_shape.back() != 8 ||
        prob_shape.back() != static_cast<int64_t>(vocab_.size()) ||
        box_shape[1] != prob_shape[1] || box_shape[0] != batch || prob_shape[0] != batch) {
      throw std::runtime_error("Table structure model output shape mismatch");
    }
    const float* box_data = outputs[box_output].GetTensorData<float>();
    const float* prob_data = outputs[prob_output].GetTensorData<float>();
    boxes->assign(box_data, box_data + batch * box_shape[1] * 8);
    probs->assign(prob_data, prob_data + batch * prob_shape[1] * prob_shape.back());
  }

  // The image in, every step's logits and boxes out of one GPU run, turned
  // into probabilities as decode_split does.
  void decode_level_zero(const std::vector<float>& tensor, std::vector<float>* boxes,
                         std::vector<float>* probs) {
#ifdef GRPARSE_TABLE_LEVEL_ZERO
    const levelzero::DecodedTable decoded = level_zero_->decode(tensor);
    // One decode runs the encoder once and the decoder over every step.
    encoder_runs_->fetch_add(1, std::memory_order_relaxed);
    decoder_runs_->fetch_add(1, std::memory_order_relaxed);
    for (int step = 0; step < decoded.steps; ++step) {
      append_probabilities(decoded.logits.data() + size_t(step) * levelzero::kVocab, probs);
    }
    boxes->assign(decoded.location.begin(), decoded.location.end());
#else
    (void)tensor;
    (void)boxes;
    (void)probs;
#endif
  }

  void append_probabilities(const float* scores, std::vector<float>* probs) const {
    const auto vocab_size = static_cast<int64_t>(vocab_.size());
    const float highest = *std::max_element(scores, scores + vocab_size);
    double total = 0.0;
    for (int64_t index = 0; index < vocab_size; ++index) total += std::exp(scores[index] - highest);
    for (int64_t index = 0; index < vocab_size; ++index) {
      probs->push_back(static_cast<float>(std::exp(scores[index] - highest) / total));
    }
  }

  // The split model: the encoder once, then one decoder step per token from
  // sos, feeding back the argmax as a one-hot, until eos after the first
  // step or kMaxSteps (the released loop's 501), with the softmax the
  // released graph applies to the structure scores.
  void decode_split(const std::vector<float>& tensor, std::vector<float>* boxes,
                     std::vector<float>* probs) {
    constexpr int kMaxSteps = 501;
    constexpr int64_t kHidden = 256;
    const auto vocab_size = static_cast<int64_t>(vocab_.size());
    const TensorView image{TensorElement::kFloat32, tensor.data(), {1, 3, kInputSize, kInputSize}};
    const Tensor features = encoder_->run(std::span(&image, 1)).front();
    std::vector<float> hidden(kHidden, 0.0F);
    std::vector<float> previous(static_cast<size_t>(vocab_size), 0.0F);
    previous[0] = 1.0F;  // sos
    for (int step = 0; step < kMaxSteps; ++step) {
      const std::array<TensorView, 3> inputs = {
          TensorView{TensorElement::kFloat32, features.bytes.data(), features.shape},
          TensorView{TensorElement::kFloat32, hidden.data(), {1, kHidden}},
          TensorView{TensorElement::kFloat32, previous.data(), {1, vocab_size}}};
      const std::vector<Tensor> outputs = step_->run(inputs);
      if (outputs.size() != 3 || outputs[0].element_count() != static_cast<size_t>(kHidden) ||
          outputs[1].element_count() != vocab_.size() || outputs[2].element_count() != 8) {
        throw std::runtime_error("Table structure decoder output shape mismatch");
      }
      const float* next_hidden = outputs[0].floats();
      const float* scores = outputs[1].floats();
      const float* location = outputs[2].floats();
      hidden.assign(next_hidden, next_hidden + kHidden);
      int64_t best = 0;
      float highest = scores[0];
      for (int64_t index = 1; index < vocab_size; ++index) {
        if (scores[index] > highest) {
          highest = scores[index];
          best = index;
        }
      }
      append_probabilities(scores, probs);
      boxes->insert(boxes->end(), location, location + 8);
      std::ranges::fill(previous, 0.0F);
      previous[static_cast<size_t>(best)] = 1.0F;
      if (step > 0 && best == vocab_size - 1) break;  // eos
    }
  }

 private:
  Ort::Env env_;
  Ort::Session session_{nullptr};
  std::unique_ptr<InferenceModel> encoder_;
  std::unique_ptr<InferenceModel> step_;
  levelzero::TableStructureGpu* level_zero_ = nullptr;  // process-wide, see TableStructureGpu::shared
  // This engine's entries in the placement list (#413): the session's on
  // the released-model path, the encoder's and decoder's on Level Zero.
  PlacementHandle session_placement_;
  std::vector<PlacementHandle> level_zero_placements_;
  // Their run counters, set by the path that builds them; the split path's
  // models count their own (make_inference_model).
  std::atomic<uint64_t>* session_runs_ = nullptr;
  std::atomic<uint64_t>* encoder_runs_ = nullptr;
  std::atomic<uint64_t>* decoder_runs_ = nullptr;
  std::string input_name_;
  std::vector<std::string> output_names_;
  std::vector<const char*> output_name_pointers_;
  std::vector<std::string> vocab_;
  // First inference compiles provider kernels; see the gate in recognize().
  bool warmed_ = false;
};

TableStructureEngine::TableStructureEngine(const std::filesystem::path& model_path)
    : impl_(std::make_unique<Impl>(model_path)) {}

TableStructureEngine::~TableStructureEngine() = default;

TableStructure TableStructureEngine::recognize(const cv::Mat& crop) {
  return impl_->recognize(crop);
}

std::vector<TableStructure> TableStructureEngine::recognize(const std::vector<cv::Mat>& crops) {
  return impl_->recognize(crops);
}

TableStructureEnginePool::TableStructureEnginePool(const std::filesystem::path& model_path,
                                                   size_t worker_count)
    : engines_(worker_count,
               [model_path] { return std::make_unique<TableStructureEngine>(model_path); }) {
  engines_.prime();
}

TableStructure TableStructureEnginePool::recognize(const cv::Mat& crop) {
  auto lease = engines_.acquire();
  try {
    return lease->recognize(crop);
  } catch (...) {
    // Same policy as OCR: a session that throws mid-inference may be wedged;
    // rebuild it on next acquire instead of reusing it.
    lease.discard();
    throw;
  }
}

std::vector<TableStructure> TableStructureEnginePool::recognize(const std::vector<cv::Mat>& crops) {
  auto lease = engines_.acquire();
  try {
    return lease->recognize(crops);
  } catch (...) {
    lease.discard();
    throw;
  }
}

}  // namespace grparse
