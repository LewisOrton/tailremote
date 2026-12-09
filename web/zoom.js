// Only the video moves. The same cached rectangle maps local input to the remote desktop.
export function createZoom(stage, video) {
  let viewport, frame, baseWidth, baseHeight, savedZoom = null;
  let scale = 1,
    maxScale = 1,
    dpr = 1,
    sourceWidth = 0,
    sourceHeight = 0;

  function offset(start, viewLength, imageLength) {
    return imageLength <= viewLength
      ? (viewLength - imageLength) / 2
      : Math.max(viewLength - imageLength, Math.min(0, start));
  }

  let onChange = null;

  function place(requested, u, v, point) {
    scale = Math.max(1, Math.min(maxScale, requested));
    const width = baseWidth * scale;
    const height = baseHeight * scale;
    const x = offset(point.x - viewport.left - u * width, viewport.width, width);
    const y = offset(point.y - viewport.top - v * height, viewport.height, height);
    frame = { left: viewport.left + x, top: viewport.top + y, width, height };
    video.style.transform = 'translate3d(' + x + 'px,' + y + 'px,0) scale(' + scale + ')';
    if (scale > 1) {
      const mid = center(viewport);
      savedZoom = {
        pixelRatio: (frame.width / sourceWidth) * dpr,
        u: (mid.x - frame.left) / frame.width,
        v: (mid.y - frame.top) / frame.height,
        sourceWidth,
        sourceHeight,
      };
    } else {
      savedZoom = null;
    }
    onChange?.();
  }

  function center(rect) {
    return { x: rect.left + rect.width / 2, y: rect.top + rect.height / 2 };
  }

  function measure() {
    const next = stage.getBoundingClientRect();
    if (!next.width || !next.height || !video.videoWidth || !video.videoHeight) {
      frame = null;
      scale = maxScale = 1;
      onChange?.();
      return;
    }
    let u = 0.5,
      v = 0.5,
      pixelRatio = 0;
    if (frame) {
      const oldCenter = center(viewport);
      u = (oldCenter.x - frame.left) / frame.width;
      v = (oldCenter.y - frame.top) / frame.height;
      pixelRatio = scale > 1 ? (frame.width / sourceWidth) * dpr : 0;
    } else if (
      savedZoom &&
      savedZoom.sourceWidth === video.videoWidth &&
      savedZoom.sourceHeight === video.videoHeight
    ) {
      ({ u, v, pixelRatio } = savedZoom);
    } else {
      savedZoom = null;
    }
    viewport = next;
    dpr = window.devicePixelRatio;
    sourceWidth = video.videoWidth;
    sourceHeight = video.videoHeight;
    const fit = Math.min(next.width / sourceWidth, next.height / sourceHeight);
    // Allow generous pinch zoom on phones even in landscape or 1x streams.
    maxScale = Math.max(5, 2 / (fit * dpr));
    baseWidth = sourceWidth * fit;
    baseHeight = sourceHeight * fit;
    video.style.width = baseWidth + 'px';
    video.style.height = baseHeight + 'px';
    place(pixelRatio ? pixelRatio / (fit * dpr) : 1, u, v, center(next));
  }

  function zoomAt(requested, anchor, target = anchor) {
    if (!frame) return;
    place(
      requested,
      (anchor.x - frame.left) / frame.width,
      (anchor.y - frame.top) / frame.height,
      target,
    );
  }

  const view = {
    get viewport() {
      return viewport;
    },
    get frame() {
      return frame;
    },
    get scale() {
      return scale;
    },
    get isZoomed() {
      return scale > 1;
    },
    zoomAt,
    panBy(dx, dy) {
      if (scale > 1) place(scale, 0, 0, { x: frame.left + dx, y: frame.top + dy });
    },
    set onChange(fn) {
      onChange = fn;
    },
  };
  new ResizeObserver(measure).observe(stage);
  video.addEventListener('resize', measure);
  video.addEventListener('emptied', measure);
  window.addEventListener('resize', measure);
  function watchDensity() {
    const query = matchMedia('(resolution: ' + window.devicePixelRatio + 'dppx)');
    query.addEventListener(
      'change',
      () => {
        measure();
        watchDensity();
      },
      { once: true },
    );
  }
  watchDensity();
  measure();
  return view;
}


export function createDesktopView(stage, video, extent, getHostScale) {
  let viewMode = 'fit';
  let viewport, imageWidth = 0, imageHeight = 0;
  stage.classList.add('desktopView');
  extent.hidden = false;

  function measure() {
    const bounds = stage.getBoundingClientRect();
    const width = stage.clientWidth;
    const height = stage.clientHeight;
    viewport = { left: bounds.left, top: bounds.top, width, height };
    const hostScale = typeof getHostScale === 'function' ? Number(getHostScale()) : 0;
    const logicalScale = hostScale > 0 ? 1 / hostScale : 1 / devicePixelRatio;
    const scale = viewMode === 'actual' ? logicalScale :
      Math.min(width / video.videoWidth, height / video.videoHeight);
    imageWidth = video.videoWidth * scale || 0;
    imageHeight = video.videoHeight * scale || 0;
    extent.style.width = imageWidth + 'px';
    extent.style.height = imageHeight + 'px';
    const left = Math.max(0, (width - imageWidth) / 2);
    const top = Math.max(0, (height - imageHeight) / 2);
    video.style.width = imageWidth + 'px';
    video.style.height = imageHeight + 'px';
    video.style.transform = 'translate(' + left + 'px,' + top + 'px)';
  }

  new ResizeObserver(measure).observe(stage);
  video.addEventListener('resize', measure);
  video.addEventListener('emptied', measure);
  window.addEventListener('resize', measure);
  function watchDensity() {
    matchMedia('(resolution: ' + devicePixelRatio + 'dppx)').addEventListener('change', () => {
      measure();
      watchDensity();
    }, { once: true });
  }
  watchDensity();
  measure();
  return {
    get viewport() { return viewport; },
    get frame() {
      if (!imageWidth || !imageHeight) return null;
      return {
        left: viewport.left + Math.max(0, (viewport.width - imageWidth) / 2) - stage.scrollLeft,
        top: viewport.top + Math.max(0, (viewport.height - imageHeight) / 2) - stage.scrollTop,
        width: imageWidth,
        height: imageHeight,
      };
    },
    get viewMode() { return viewMode; },
    setViewMode(next) {
      viewMode = next;
      stage.classList.toggle('actualPixels', next === 'actual');
      stage.scrollTo(0, 0);
      measure();
    },
  };
}
