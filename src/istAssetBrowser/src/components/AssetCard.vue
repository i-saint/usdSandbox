<script setup lang="ts">
import { computed, nextTick, onMounted, ref, watch } from 'vue'
import ProgressSpinner from 'primevue/progressspinner'
import Tag from 'primevue/tag'

const props = defineProps<{
  fileName: string
  screenshotUrl: string
  videoUrl: string
  cardWidth: number
  videoEnabled: boolean
}>()

const emit = defineEmits<{ preview: [] }>()

const imgRef = ref<HTMLImageElement | null>(null)
const imageState = ref<'loading' | 'loaded' | 'error'>('loading')
const hovering = ref(false)
const videoPlaying = ref(false)
const videoError = ref(false)

watch(() => [props.videoUrl, props.videoEnabled], () => {
  videoPlaying.value = false
  videoError.value = false
})

function leaveCard() {
  hovering.value = false
  videoPlaying.value = false
  videoError.value = false
}

function onVideoError() {
  videoPlaying.value = false
  videoError.value = true
  console.warn(`Turntable video unavailable: ${props.videoUrl}`)
}

function checkAlreadyLoaded() {
  const el = imgRef.value
  if (el && el.complete && el.naturalWidth > 0) {
    imageState.value = 'loaded'
  }
}

watch(
  () => props.screenshotUrl,
  () => {
    imageState.value = 'loading'
    void nextTick(checkAlreadyLoaded)
  },
)

onMounted(() => {
  checkAlreadyLoaded()
})

const extensionLabel = computed(() => {
  const dotIdx = props.fileName.lastIndexOf('.')
  return dotIdx >= 0 ? props.fileName.slice(dotIdx + 1).toUpperCase() : 'ASSET'
})

const tagSeverity = computed(() => {
  const ext = extensionLabel.value.toLowerCase()
  if (ext === 'fbx') return 'warn'
  if (ext.startsWith('usd')) return 'info'
  return 'secondary'
})

function onLoad() {
  imageState.value = 'loaded'
}

function onError() {
  imageState.value = 'error'
}
</script>

<template>
  <div
    class="asset-card"
    :style="{ width: `${cardWidth}px` }"
    :title="fileName"
    role="button"
    tabindex="0"
    :aria-label="`${fileName} のプレビュー`"
    @mouseenter="hovering = true"
    @mouseleave="leaveCard"
    @click="emit('preview')"
    @keydown.enter.prevent="emit('preview')"
    @keydown.space.prevent="emit('preview')"
  >
    <div class="thumb-box" :style="{ height: `${cardWidth}px` }">
      <img
        v-if="imageState !== 'error'"
        ref="imgRef"
        :src="screenshotUrl"
        :alt="fileName"
        class="thumb-img"
        :class="{ 'is-loading': imageState === 'loading' }"
        loading="lazy"
        @load="onLoad"
        @error="onError"
      />

      <div v-if="imageState === 'loading'" class="thumb-overlay">
        <ProgressSpinner
          style="width: 28px; height: 28px"
          strokeWidth="4"
          animationDuration=".8s"
        />
      </div>

      <div v-else-if="imageState === 'error'" class="thumb-placeholder thumb-error">
        <i class="pi pi-box" style="font-size: 2rem" />
        <span>No Preview</span>
      </div>

      <video
        v-if="hovering && videoEnabled && imageState === 'loaded' && !videoError"
        :key="videoUrl"
        :src="videoUrl"
        class="thumb-video"
        :class="{ 'is-playing': videoPlaying }"
        autoplay
        muted
        loop
        playsinline
        preload="auto"
        @playing="videoPlaying = true"
        @error="onVideoError"
      />

      <Tag :value="extensionLabel" :severity="tagSeverity" class="ext-badge" />
    </div>

    <div class="asset-footer">
      <span class="asset-name">{{ fileName }}</span>
    </div>
  </div>
</template>

<style scoped>
.asset-card {
  display: flex;
  flex-direction: column;
  cursor: pointer;
  background: #1c1f24;
  border: 1px solid #2c313a;
  border-radius: 8px;
  overflow: hidden;
  transition:
    border-color 0.15s ease,
    transform 0.15s ease;
}

.asset-card:hover {
  border-color: #60a5fa;
  transform: translateY(-2px);
}

.thumb-box {
  position: relative;
  width: 100%;
  background: #14161a;
  display: flex;
  align-items: center;
  justify-content: center;
  overflow: hidden;
}

.thumb-img {
  width: 100%;
  height: 100%;
  object-fit: contain;
  display: block;
  transition: opacity 0.12s ease;
}

.thumb-img.is-loading {
  opacity: 0;
}

.thumb-video {
  position: absolute;
  inset: 0;
  width: 100%;
  height: 100%;
  object-fit: contain;
  opacity: 0;
  pointer-events: none;
  transition: opacity 0.12s ease;
}

.thumb-video.is-playing {
  opacity: 1;
}

.thumb-overlay {
  position: absolute;
  inset: 0;
  display: flex;
  align-items: center;
  justify-content: center;
  pointer-events: none;
}

.thumb-placeholder {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 6px;
  color: #6b7280;
  font-size: 0.78rem;
}

.ext-badge {
  position: absolute;
  top: 6px;
  right: 6px;
  font-size: 0.68rem;
  padding: 2px 6px;
  opacity: 0.92;
}

.asset-footer {
  padding: 8px 10px;
  border-top: 1px solid #262a32;
}

.asset-name {
  display: block;
  font-size: 0.84rem;
  color: #e5e7eb;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}
</style>
