#ifdef TRACY_ENABLE
#include "render/tracy.h"

#include "render/fx_renderer/fx_renderer.h"
#include "render/vk/vk_device.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tracy/TracyC.h>
#include <vulkan/vulkan.h>
#include <wlr/util/log.h>

// Must fit in uint16_t queryId used by Tracy's GPU zone API.
#define QUERY_QUEUE_LEN (64 * 1024)
#define TRACY_GPU_CONTEXT_TYPE_VULKAN 2
#define RED4 0x8b0000

static atomic_int id_counter = 0;

struct tracy_data {
  struct fx_renderer* renderer;
  VkQueryPool query_pool;
  uint64_t timestamp_mask;
  uint8_t context_id;

  struct {
    uint32_t head;
    uint32_t tail;
    struct {
      VkCommandBuffer cmd;
      bool discarded;
    } queries[QUERY_QUEUE_LEN];
  } queue;
};

static bool reset_queries(struct fx_vk_device* vk, VkQueryPool pool, uint32_t first, uint32_t count) {
  if (count == 0) {
    return true;
  }
  if (vk->has_host_query_reset) {
    vkResetQueryPool(vk->dev, pool, first, count);
    return true;
  }
  VkCommandBuffer cmd = fx_vk_begin_oneshot(vk);
  if (cmd == VK_NULL_HANDLE) {
    return false;
  }
  vkCmdResetQueryPool(cmd, pool, first, count);
  return fx_vk_end_oneshot(vk, cmd);
}

static void reset_pending_queries(struct tracy_data* tracy_data) {
  struct fx_renderer* renderer = tracy_data->renderer;
  struct fx_vk_device* vk = renderer->vk;
  if (vk != NULL && vk->active_cmd != VK_NULL_HANDLE) {
    return;
  }
  for (size_t i = 0; i < FX_VK_MAX_FRAMES_IN_FLIGHT; i++) {
    if (renderer->frames[i].in_flight) {
      return;
    }
  }
  uint32_t head = tracy_data->queue.head;
  uint32_t tail = tracy_data->queue.tail;
  if (vk != NULL && vk->dev != VK_NULL_HANDLE) {
    if (head > tail) {
      reset_queries(vk, tracy_data->query_pool, tail, head - tail);
    } else if (head < tail) {
      reset_queries(vk, tracy_data->query_pool, tail, QUERY_QUEUE_LEN - tail);
      reset_queries(vk, tracy_data->query_pool, 0, head);
    }
  }
  tracy_data->queue.head = 0;
  tracy_data->queue.tail = 0;
}

void tracy_gpu_context_finish_batch(struct tracy_data* tracy_data, VkCommandBuffer cmd, bool submitted) {
  if (tracy_data == NULL) {
    return;
  }
  for (uint32_t q = tracy_data->queue.tail; q != tracy_data->queue.head; q = (q + 1) % QUERY_QUEUE_LEN) {
    if (tracy_data->queue.queries[q].cmd == cmd) {
      tracy_data->queue.queries[q].cmd = VK_NULL_HANDLE;
      tracy_data->queue.queries[q].discarded = !submitted;
    }
  }
}

static bool get_next_query_index(struct tracy_data* tracy_data, VkCommandBuffer cmd, uint32_t* out_id) {
  const uint32_t next_head = (tracy_data->queue.head + 1) % QUERY_QUEUE_LEN;
  if (next_head == tracy_data->queue.tail) {
    return false;
  }
  *out_id = tracy_data->queue.head;
  tracy_data->queue.queries[*out_id].cmd = cmd;
  tracy_data->queue.queries[*out_id].discarded = false;
  tracy_data->queue.head = next_head;
  return true;
}

void tracy_gpu_zone_begin(
    struct tracy_data* tracy_data, struct tracy_gpu_zone_context* out_ctx, const int line, const char* source,
    const char* func, const char* name
) {
  if (out_ctx == NULL || tracy_data == NULL || tracy_data->query_pool == VK_NULL_HANDLE) {
    return;
  }

  out_ctx->tracy_data = tracy_data;
#ifdef TRACY_ON_DEMAND
  out_ctx->is_active = TracyCIsConnected;
#else
  out_ctx->is_active = true;
#endif

  if (!out_ctx->is_active) {
    return;
  }

  struct fx_vk_device* vk = tracy_data->renderer->vk;
  if (vk == NULL || vk->active_cmd == VK_NULL_HANDLE) {
    out_ctx->is_active = false;
    return;
  }

  uint32_t head = tracy_data->queue.head;
  uint32_t tail = tracy_data->queue.tail;
  if (((head + 1) % QUERY_QUEUE_LEN) == tail || ((head + 2) % QUERY_QUEUE_LEN) == tail) {
    out_ctx->is_active = false;
    return;
  }

  uint32_t query = 0;
  if (!get_next_query_index(tracy_data, vk->active_cmd, &query)) {
    out_ctx->is_active = false;
    return;
  }

  vkCmdWriteTimestamp2(vk->active_cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, tracy_data->query_pool, query);

  uint64_t srcloc = ___tracy_alloc_srcloc_name(line, source, strlen(source), func, strlen(func), name, strlen(name), 0);

  const struct ___tracy_gpu_zone_begin_data data = {
      .context = tracy_data->context_id,
      .queryId = (uint16_t)query,
      .srcloc = srcloc,
  };
  ___tracy_emit_gpu_zone_begin_alloc(data);
}

void tracy_gpu_zone_end(struct tracy_gpu_zone_context* ctx) {
  if (ctx == NULL || ctx->tracy_data == NULL || !ctx->is_active) {
    return;
  }
  ctx->is_active = false;
  struct tracy_data* tracy_data = ctx->tracy_data;
  struct fx_vk_device* vk = tracy_data->renderer->vk;
  if (vk == NULL || vk->active_cmd == VK_NULL_HANDLE || tracy_data->query_pool == VK_NULL_HANDLE) {
    return;
  }

  uint32_t query = 0;
  if (!get_next_query_index(tracy_data, vk->active_cmd, &query)) {
    return;
  }

  vkCmdWriteTimestamp2(vk->active_cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, tracy_data->query_pool, query);

  const struct ___tracy_gpu_zone_end_data data = {
      .context = tracy_data->context_id,
      .queryId = (uint16_t)query,
  };
  ___tracy_emit_gpu_zone_end(data);
}

void tracy_gpu_context_collect(struct tracy_data* tracy_data) {
  if (tracy_data == NULL || tracy_data->query_pool == VK_NULL_HANDLE) {
    return;
  }

  struct fx_vk_device* vk = tracy_data->renderer->vk;
  if (vk == NULL || vk->dev == VK_NULL_HANDLE) {
    return;
  }

  TracyCZoneC(ctx, RED4, true);

  if (tracy_data->queue.tail == tracy_data->queue.head) {
    goto done;
  }

#ifdef TRACY_ON_DEMAND
  if (!TracyCIsConnected) {
    reset_pending_queries(tracy_data);
    goto done;
  }
#endif

  uint32_t reset_start = tracy_data->queue.tail;
  uint32_t reset_count = 0;

  while (tracy_data->queue.tail != tracy_data->queue.head) {
    uint32_t q = tracy_data->queue.tail;
    if (tracy_data->queue.queries[q].cmd != VK_NULL_HANDLE) {
      break;
    }

    uint64_t timestamp = 0;
    if (!tracy_data->queue.queries[q].discarded) {
      uint64_t results[2] = {0, 0};
      VkResult res = vkGetQueryPoolResults(
          vk->dev, tracy_data->query_pool, q, 1, sizeof(results), results, sizeof(results),
          VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT
      );
      if (res == VK_NOT_READY || (res == VK_SUCCESS && results[1] == 0)) {
        break;
      }
      if (res != VK_SUCCESS) {
        wlr_log(WLR_ERROR, "vkGetQueryPoolResults failed: %d", res);
        break;
      }
      timestamp = results[0];
    }

    const struct ___tracy_gpu_time_data data = {
        .context = tracy_data->context_id,
        .gpuTime = (int64_t)(timestamp & tracy_data->timestamp_mask),
        .queryId = (uint16_t)q,
    };
    ___tracy_emit_gpu_time(data);

    tracy_data->queue.tail = (tracy_data->queue.tail + 1) % QUERY_QUEUE_LEN;
    reset_count++;
    if (tracy_data->queue.tail == 0) {
      reset_queries(vk, tracy_data->query_pool, reset_start, reset_count);
      reset_start = 0;
      reset_count = 0;
    }
  }

  if (reset_count > 0) {
    reset_queries(vk, tracy_data->query_pool, reset_start, reset_count);
  }

done:
  TracyCZoneEnd(ctx);
}

void tracy_gpu_context_destroy(struct tracy_data* tracy_data) {
  if (tracy_data == NULL) {
    return;
  }

  struct fx_vk_device* vk = tracy_data->renderer->vk;
  if (vk != NULL && vk->dev != VK_NULL_HANDLE && tracy_data->query_pool != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(vk->dev);
    vkDestroyQueryPool(vk->dev, tracy_data->query_pool, NULL);
  }
  free(tracy_data);
}

struct tracy_data* tracy_gpu_context_new(struct fx_renderer* renderer) {
  assert(renderer);
  struct fx_vk_device* vk = renderer->vk;
  if (vk == NULL || vk->dev == VK_NULL_HANDLE) {
    return NULL;
  }

  if (vk->timestamp_valid_bits == 0 || vk->timestamp_period <= 0.0F) {
    wlr_log(WLR_INFO, "Disabling Tracy Vulkan GPU zones: device timestamps unsupported");
    return NULL;
  }

  struct tracy_data* tracy_data = calloc(1, sizeof(*tracy_data));
  if (tracy_data == NULL) {
    wlr_log_errno(WLR_ERROR, "Allocation failed");
    return NULL;
  }

  tracy_data->renderer = renderer;
  tracy_data->timestamp_mask =
      vk->timestamp_valid_bits >= 64 ? UINT64_MAX : ((1ULL << vk->timestamp_valid_bits) - 1ULL);

  VkQueryPoolCreateInfo qp_info = {
      .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP,
      .queryCount = QUERY_QUEUE_LEN,
  };
  if (vkCreateQueryPool(vk->dev, &qp_info, NULL, &tracy_data->query_pool) != VK_SUCCESS) {
    wlr_log(WLR_ERROR, "Failed to create Tracy Vulkan timestamp query pool");
    free(tracy_data);
    return NULL;
  }

  if (!reset_queries(vk, tracy_data->query_pool, 0, QUERY_QUEUE_LEN)) {
    wlr_log(WLR_ERROR, "Failed to reset Tracy Vulkan timestamp query pool");
    vkDestroyQueryPool(vk->dev, tracy_data->query_pool, NULL);
    free(tracy_data);
    return NULL;
  }

  int64_t initial_gpu_time = 0;
  VkCommandBuffer cmd = fx_vk_begin_oneshot(vk);
  if (cmd != VK_NULL_HANDLE) {
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, tracy_data->query_pool, 0);
    if (fx_vk_end_oneshot(vk, cmd)) {
      uint64_t ts = 0;
      if (vkGetQueryPoolResults(
              vk->dev, tracy_data->query_pool, 0, 1, sizeof(ts), &ts, sizeof(ts),
              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT
          )
          == VK_SUCCESS) {
        initial_gpu_time = (int64_t)(ts & tracy_data->timestamp_mask);
      }
    }
    reset_queries(vk, tracy_data->query_pool, 0, 1);
  }

  tracy_data->context_id = ++id_counter;
  tracy_data->queue.head = 0;
  tracy_data->queue.tail = 0;

  const struct ___tracy_gpu_new_context_data data = {
      .context = tracy_data->context_id,
      .gpuTime = initial_gpu_time,
      .period = vk->timestamp_period,
      .flags = 0,
      .type = TRACY_GPU_CONTEXT_TYPE_VULKAN,
  };
  ___tracy_emit_gpu_new_context(data);

  char ctx_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 32];
  snprintf(ctx_name, sizeof(ctx_name), "FX Renderer (Vulkan): %s", vk->device_name);
  const struct ___tracy_gpu_context_name_data name_data = {
      .context = tracy_data->context_id,
      .name = ctx_name,
      .len = (uint16_t)strlen(ctx_name),
  };
  ___tracy_emit_gpu_context_name(name_data);

  return tracy_data;
}
#endif /* ifdef TRACY_ENABLE */
