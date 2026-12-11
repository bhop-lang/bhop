### Images in the prompt

Copy a screenshot, focus Railgun’s prompt, and press **Ctrl+V**. Railgun reads the
clipboard on the machine where it is running (macOS pasteboard, `wl-paste` on
Wayland, or `xclip` on X11). Alternatively, use your terminal’s normal paste to
insert the path of a local PNG, JPEG, GIF, or WebP file. Other pasted text stays
in the editor.

Images appear above the prompt. Click the red **×** next to an image to remove
it, or press **Enter** to send the remaining images with or without text. A
prompt can contain up to four images of up to 8 MiB each. Sending an image
shares its contents with the configured model; use a vision-capable Responses
endpoint. The agent can also inspect an image from disk with `load_image(path,
reason)`.
