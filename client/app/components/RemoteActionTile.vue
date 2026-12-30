<template>
  <!--
    An action cart: one press runs its steps in order on the server (recall
    a scene, mute the band, start the walk-in loop on the lights). It flashes
    when the server has done it, and stays marked with the reason when it
    couldn't, until it is pressed again.
  -->
  <button
    type="button"
    class="ra"
    :class="{
      'ra--busy': busy,
      'ra--ok': press?.ok === true,
      'ra--failed': press?.ok === false,
      'ra--blocked': !!blocked,
      'ra--editing': editing,
      'ra--light': lightFill,
    }"
    :style="tileStyle"
    :title="press?.ok === false ? press.error : blocked || undefined"
    :aria-disabled="blocked ? 'true' : undefined"
    :tabindex="editing ? -1 : undefined"
    @click="onPress"
  >
    <span v-if="control.icon" class="material-symbols-rounded ra-icon" aria-hidden="true">{{ control.icon }}</span>
    <span class="ra-label">{{ control.label || t('remote.button') }}</span>
    <span v-if="busy" class="material-symbols-rounded ra-state ra-spin" aria-hidden="true">progress_activity</span>
    <span v-else-if="press?.ok === false" class="material-symbols-rounded ra-state" aria-hidden="true">error</span>
    <span v-else-if="blocked" class="material-symbols-rounded ra-state" aria-hidden="true">block</span>
    <span v-if="press?.ok === false" class="ra-sr" role="status">{{ press.error }}</span>
  </button>
</template>

<script setup lang="ts">
import type { RemoteControl } from '~/types/remote';
import { luminance } from '~/utils/accentPalette';

const props = defineProps<{
  control: RemoteControl;
  editing?: boolean;
  blocked?: string;
}>();

const { t } = useLocalization();
const { fire, presses, pressing } = useRemote();

const busy = computed(() => pressing.value.has(props.control.id));

// The flash: a success shows for a moment, a failure until the next press.
const now = ref(Date.now());
let timer: ReturnType<typeof setTimeout> | null = null;
const press = computed(() => {
  const p = presses.value[props.control.id];
  if (!p) return null;
  return !p.ok || now.value - p.at < 900 ? p : null;
});
watch(() => presses.value[props.control.id], (p) => {
  now.value = Date.now();
  if (timer) clearTimeout(timer);
  if (p?.ok) timer = setTimeout(() => { now.value = Date.now(); }, 950);
});
onBeforeUnmount(() => { if (timer) clearTimeout(timer); });

const lightFill = computed(() => !!props.control.color && luminance(props.control.color) > 0.45);
const tileStyle = computed(() => (props.control.color ? { '--ra-color': props.control.color } : undefined));

function onPress() {
  if (props.editing || props.blocked || busy.value) return;
  void fire(props.control.id);
}
</script>

<style scoped lang="scss">
.ra {
  --ra-color: var(--color-accent);
  position: relative;
  width: 100%;
  height: 100%;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 4px;
  padding: 8px;
  box-sizing: border-box;
  border: 2px solid transparent;
  border-radius: var(--border-radius-lg);
  background: var(--ra-color);
  color: #fff;
  font: inherit;
  cursor: pointer;
  overflow: hidden;
  touch-action: manipulation;
  user-select: none;
  -webkit-user-select: none;
  -webkit-tap-highlight-color: transparent;
  transition: transform 80ms ease, filter 120ms ease, border-color 120ms ease;

  &:hover { filter: brightness(1.08); }
  &:active { transform: scale(0.97); filter: brightness(0.92); }
  &:focus-visible { outline: 2px solid var(--color-text-primary); outline-offset: 2px; }
}

// A tile's size decides how much fits: a short row (a phone with many
// columns) keeps a small icon and two lines of label.
.ra { container-type: size; }

@container (max-height: 76px) {
  .ra-icon { font-size: 18px; }
  .ra-label { font-size: 12px; -webkit-line-clamp: 2; }
}

@container (max-height: 52px) {
  .ra-icon { display: none; }
}

.ra--light { color: #111; }

.ra-icon { font-size: 28px; line-height: 1; }

@container (min-height: 140px) {
  .ra-icon { font-size: 40px; }
  .ra-label { font-size: 16px; }
}

.ra-label {
  font-weight: 700;
  font-size: 14px;
  line-height: 1.15;
  text-align: center;
  overflow-wrap: anywhere;
  display: -webkit-box;
  -webkit-line-clamp: 3;
  -webkit-box-orient: vertical;
  overflow: hidden;
}

.ra-state {
  position: absolute;
  top: 6px;
  right: 6px;
  font-size: 18px;
}

.ra-spin { animation: ra-spin 0.9s linear infinite; }
@keyframes ra-spin { to { transform: rotate(360deg); } }

.ra--ok {
  border-color: var(--color-success);
  box-shadow: 0 0 0 3px color-mix(in srgb, var(--color-success) 45%, transparent);
}

.ra--failed {
  border-color: var(--color-danger);
  box-shadow: 0 0 0 3px color-mix(in srgb, var(--color-danger) 45%, transparent);
}

.ra--blocked { opacity: 0.5; cursor: not-allowed; }

.ra--editing {
  cursor: inherit;
  &:hover, &:active { filter: none; transform: none; }
}

.ra-sr {
  position: absolute;
  width: 1px;
  height: 1px;
  overflow: hidden;
  clip: rect(0 0 0 0);
}
</style>
