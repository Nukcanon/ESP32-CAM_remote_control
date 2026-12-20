#pragma once
#pragma GCC optimize("O3")

#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_heap_caps.h>

// 흑백 80x60 사진 → 합성곱 3번 → 완전연결 2번 → 방향 4개의 확률
#define IMG_W 80
#define IMG_H 60
#define CLASSES 4
#define HIDDEN 48

// PC에서 함께 올린 설정과 모델 (스튜디오가 만듦)
struct ModelHeader {
  char magic[4]; // "AIDR"
  int32_t count; // 가중치 개수
  uint32_t crc;
  int32_t flipH, flipV;
  int32_t top, bottom, left, right; // 가리기 (640x480 기준)
};

// 가로, 세로, 채널. 가장자리에 0을 채울 칸 수(왼쪽, 오른쪽, 위, 아래)는 케라스의 padding="same"과 같음
struct Layer {
  int w, h, c, left, right, top, bottom;
  float *data;
  int rowSize() { return (left + w + right) * c; }
  float *at(int y, int x) { return data + (y + top) * rowSize() + (x + left) * c; }
  bool create() {
    size_t size = (top + h + bottom) * rowSize() * sizeof(float);
    data = (float *)heap_caps_calloc(1, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!data) data = (float *)ps_calloc(1, size);
    return data != NULL;
  }
};

class SmallCNN {
public:
  ModelHeader head;
  Layer input = {IMG_W, IMG_H, 1, 1, 2, 1, 2};
  Layer conv1 = {40, 30, 12, 0, 1, 0, 1};
  Layer conv2 = {20, 15, 24, 0, 1, 1, 1};
  Layer conv3 = {10, 8, 32, 0, 0, 0, 0};
  float result[CLASSES];

  bool begin() {
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (!part || esp_partition_read(part, 0, &head, sizeof(head)) != ESP_OK) return false;

    const int convCount = 12 * 5 * 5 + 12 + 24 * 3 * 3 * 12 + 24 + 32 * 3 * 3 * 24 + 32;
    const int denseCount = HIDDEN * 10 * 8 * 32 + HIDDEN + CLASSES * HIDDEN + CLASSES;
    if (memcmp(head.magic, "AIDR", 4) != 0 || head.count != convCount + denseCount) return false;

    // 합성곱 가중치는 빠른 내부 메모리에, 큰 완전연결 가중치는 PSRAM에 둠
    convWeight = (float *)heap_caps_malloc(convCount * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!convWeight) convWeight = (float *)ps_malloc(convCount * 4);
    denseWeight = (float *)ps_malloc(denseCount * 4);
    if (!convWeight || !denseWeight) return false;
    esp_partition_read(part, sizeof(head), convWeight, convCount * 4);
    esp_partition_read(part, sizeof(head) + convCount * 4, denseWeight, denseCount * 4);
    uint32_t crc = esp_rom_crc32_le(0, (uint8_t *)convWeight, convCount * 4);
    crc = esp_rom_crc32_le(crc, (uint8_t *)denseWeight, denseCount * 4);
    return crc == head.crc && input.create() && conv1.create() && conv2.create() && conv3.create();
  }

  // 가장 확률이 높은 방향의 번호
  int predict() {
    float *w = convWeight;
    w = conv(input, conv1, 5, w);
    w = conv(conv1, conv2, 3, w);
    conv(conv2, conv3, 3, w);

    float hidden[HIDDEN];
    w = dense(conv3.data, 10 * 8 * 32, hidden, HIDDEN, denseWeight);
    for (int i = 0; i < HIDDEN; i++) hidden[i] = max(hidden[i], 0.0f); // ReLU
    dense(hidden, HIDDEN, result, CLASSES, w);

    // softmax: 합이 1인 확률로 바꿈
    float top = result[0], sum = 0;
    for (float r : result) top = max(top, r);
    for (float &r : result) sum += (r = exp(r - top));
    int best = 0;
    for (int i = 0; i < CLASSES; i++) {
      result[i] /= sum;
      if (result[i] > result[best]) best = i;
    }
    return best;
  }

private:
  float *convWeight, *denseWeight;

  // 곱해서 모두 더하기. CNN 계산의 거의 전부
  static inline float dot(const float *a, const float *b, int n) {
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (; n >= 4; n -= 4, a += 4, b += 4) {
      s0 += a[0] * b[0];
      s1 += a[1] * b[1];
      s2 += a[2] * b[2];
      s3 += a[3] * b[3];
    }
    for (; n > 0; n--) s0 += *a++ * *b++;
    return s0 + s1 + s2 + s3;
  }

  // 합성곱 (두 칸씩 이동) + ReLU. 다음 층의 가중치 위치를 돌려줌
  float *conv(Layer &in, Layer &out, int k, float *weight) {
    int line = k * in.c, size = k * line, rowSize = in.rowSize();
    float *bias = weight + size * out.c;
    for (int y = 0; y < out.h; y++) {
      for (int x = 0; x < out.w; x++) {
        const float *from = in.data + y * 2 * rowSize + x * 2 * in.c;
        float *to = out.at(y, x);
        const float *w = weight;
        for (int c = 0; c < out.c; c++) {
          float sum = bias[c];
          for (int i = 0; i < k; i++, w += line) sum += dot(from + i * rowSize, w, line);
          to[c] = sum > 0 ? sum : 0;
        }
      }
    }
    return bias + out.c;
  }

  // 완전연결
  float *dense(const float *in, int n, float *out, int m, float *weight) {
    float *bias = weight + n * m;
    for (int i = 0; i < m; i++) out[i] = bias[i] + dot(in, weight + i * n, n);
    return bias + m;
  }
};
