export function bindBackgroundControls(controls, { createProcessor, apply, feedback, signal }) {
  const mode = controls.querySelector("select");
  const imageLabel = controls.querySelector("[data-background-image]");
  const image = imageLabel.querySelector("input");
  let active = "off";
  mode.value = active;
  image.value = "";
  imageLabel.hidden = true;
  mode.disabled = image.disabled = false;

  async function update() {
    const selected = mode.value;
    imageLabel.hidden = selected !== "image";
    if (selected === "image" && !image.files[0]) {
      feedback("Choose an image for your camera background.");
      return;
    }
    mode.disabled = image.disabled = true;
    feedback(selected === "off" ? "" : "Preparing camera background…");
    try {
      const processor = selected === "off" ? null : createProcessor({ mode: selected, image: image.files[0] });
      await apply(processor);
      if (signal.aborted) return;
      active = selected;
      feedback({ off: "Background effects off.", blur: "Background blur selected.", image: "Background image selected." }[selected]);
    } catch (error) {
      if (signal.aborted) return;
      mode.value = active;
      image.value = "";
      imageLabel.hidden = active !== "image";
      feedback(error.message || "The camera background could not be changed.");
    } finally {
      if (!signal.aborted) mode.disabled = image.disabled = false;
    }
  }

  mode.addEventListener("change", update, { signal });
  image.addEventListener("change", update, { signal });
}
