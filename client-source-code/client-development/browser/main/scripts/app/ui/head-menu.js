// provides the connection and bookmark menus. initialized by main.js

/**
 * @brief binds connection and bookmark menus, outside clicks and Escape
 *
 * @return void
 */
function head_menu__init()
{
    let connections_button = document.getElementById("connections-menu-button");
    let bookmarks_button = document.getElementById("bookmarks-menu-button");
    let connect_item = document.getElementById("connections-menu-connect");
    let disconnect_item = document.getElementById("connections-menu-disconnect");
    let close_button = document.getElementById("connect-window-close-button");

    if (connections_button == null || bookmarks_button == null || connect_item == null || disconnect_item == null)
    {
        return;
    }

    connections_button.onclick = function(event)
    {
        event.stopPropagation();
        head_menu__toggle("connections-menu");
    };

    bookmarks_button.onclick = function(event)
    {
        event.stopPropagation();
        head_menu__toggle("bookmarks-menu");
    };

    connect_item.onclick = function()
    {
        head_menu__close_all();

        // disable Connect while connected
        if (connect_item.classList.contains("is-disabled") == false)
        {
            connection__show_connect_window();
        }
    };

    // confirm before disconnecting
    disconnect_item.onclick = function(event)
    {
        event.stopPropagation();

        if (disconnect_item.classList.contains("is-disabled") == true)
        {
            head_menu__close_all();
            return;
        }

        if (disconnect_item.classList.contains("is-confirming") == false)
        {
            head_menu__show_disconnect_question();
        }
    };

    if (close_button != null)
    {
        close_button.onclick = connection__hide_connect_window;
    }

    // close menus on outside clicks
    document.addEventListener("click", head_menu__close_all);
    document.addEventListener("keydown", function(event)
    {
        if (event.key === "Escape")
        {
            head_menu__close_all();
        }
    });

    // the "disconnect" entry follows every change of the connection state
    g_connection_status_listeners.push(function()
    {
        head_menu__refresh_connections_items();
    });
    head_menu__refresh_connections_items();
    head_menu__render_bookmarks();
}

/**
 * @brief toggles one menu and closes the other
 *
 * @param string menu_id -> "connections-menu" or "bookmarks-menu"
 *
 * @return void
 */
function head_menu__toggle(menu_id)
{
    let menu = document.getElementById(menu_id);

    if (menu == null)
    {
        return;
    }

    let is_open = menu.classList.contains("is-open");

    head_menu__close_all();

    if (is_open == true)
    {
        return;
    }

    if (menu_id === "bookmarks-menu")
    {
        head_menu__render_bookmarks();
    }

    menu.classList.add("is-open");
    menu.querySelector(".head-menu-dropdown-list").style.display = "block";
}

/**
 * @brief asks for confirmation before disconnecting
 *
 * @return void
 */
function head_menu__show_disconnect_question()
{
    let disconnect_item = document.getElementById("connections-menu-disconnect");
    let question = document.createElement("span");
    let yes = document.createElement("span");
    let no = document.createElement("span");

    if (disconnect_item == null)
    {
        return;
    }

    disconnect_item.classList.add("is-confirming");
    disconnect_item.innerHTML = "";
    question.textContent = "disconnect from the server?";
    yes.className = "head-menu-answer head-menu-answer-yes";
    yes.textContent = "yes";
    no.className = "head-menu-answer";
    no.textContent = "no";

    yes.onclick = function(event)
    {
        event.stopPropagation();
        head_menu__close_all();
        connection__disconnect_by_user();
    };

    no.onclick = function(event)
    {
        event.stopPropagation();
        head_menu__reset_disconnect_item();
    };

    disconnect_item.appendChild(question);
    disconnect_item.appendChild(yes);
    disconnect_item.appendChild(no);
}

/**
 * @brief restores the Disconnect menu item
 *
 * @return void
 */
function head_menu__reset_disconnect_item()
{
    let disconnect_item = document.getElementById("connections-menu-disconnect");

    if (disconnect_item != null && disconnect_item.classList.contains("is-confirming") == true)
    {
        disconnect_item.classList.remove("is-confirming");
        disconnect_item.textContent = "disconnect";
    }
}

/**
 * @brief closes open menus and cancels disconnect confirmation
 *
 * @return void
 */
function head_menu__close_all()
{
    let menus = document.getElementsByClassName("head-menu-dropdown");

    head_menu__reset_disconnect_item();

    for (let i = 0; i < menus.length; i++)
    {
        let list = menus[i].querySelector(".head-menu-dropdown-list");

        menus[i].classList.remove("is-open");

        if (list != null)
        {
            list.style.display = "none";
        }
    }
}

/**
 * @brief updates Connect and Disconnect availability from connection state
 *
 * @return void
 */
function head_menu__refresh_connections_items()
{
    let connect_item = document.getElementById("connections-menu-connect");
    let disconnect_item = document.getElementById("connections-menu-disconnect");

    if (connect_item == null || disconnect_item == null)
    {
        return;
    }

    let is_connected = (g_is_authenticated == true || g_connection_status.state === "connected");
    let is_disconnect_available = (is_connected == true || g_connection_status.state === "connecting");

    connect_item.classList.toggle("is-disabled", is_connected == true);
    disconnect_item.classList.toggle("is-disabled", is_disconnect_available == false);
}

/**
 * @brief checks whether a connection is active
 *
 * @return boolean true when authenticated or the connection phase is connected
 */
function head_menu__is_connected()
{
    return (g_is_authenticated == true || g_connection_status.state === "connected");
}

/**
 * @brief rebuilds saved server rows and the row for adding a bookmark
 *
 * @return void
 */
function head_menu__render_bookmarks()
{
    let list = document.getElementById("bookmarks-menu-list");

    if (list == null || typeof connection__read_server_bookmarks !== "function")
    {
        return;
    }

    let bookmarks = connection__read_server_bookmarks();

    list.innerHTML = "";

    if (bookmarks.length == 0)
    {
        let note = document.createElement("p");

        note.className = "head-menu-dropdown-note";
        note.textContent = "no saved servers";
        list.appendChild(note);
    }

    for (let i = 0; i < bookmarks.length; i++)
    {
        let row = document.createElement("p");
        let label = document.createElement("span");
        let remove = document.createElement("span");

        row.className = "head-menu-dropdown-item bookmarks-menu-item";
        // disable bookmark connections while connected. keep deletion available
        row.classList.toggle("is-disabled", head_menu__is_connected());
        row.setAttribute("data-bookmark-index", i);
        row.title = bookmarks[i].host + ":" + bookmarks[i].port;
        label.textContent = bookmarks[i].name;
        remove.className = "bookmarks-menu-item-delete";
        remove.textContent = "✕";
        remove.title = "delete this bookmark";
        row.appendChild(label);
        row.appendChild(remove);

        row.onclick = function(event)
        {
            event.stopPropagation();
            head_menu__close_all();

            if (event.target === remove)
            {
                head_menu__delete_bookmark(i);
                return;
            }

            if (head_menu__is_connected() == true)
            {
                return;
            }

            head_menu__connect_to_bookmark(i);
        };

        list.appendChild(row);
    }

    head_menu__append_bookmark_save_row(list);
}

/**
 * @brief adds the bookmark name field and Save button
 *
 * @param HTMLElement list -> the list the row is appended to
 *
 * @return void
 */
function head_menu__append_bookmark_save_row(list)
{
    let save_row = document.createElement("div");
    let name_input = document.createElement("input");
    let save_button = document.createElement("input");

    save_row.className = "bookmarks-menu-save-row";
    name_input.type = "text";
    name_input.id = "bookmarks-menu-name";
    name_input.maxLength = 40;
    name_input.placeholder = "name this server";
    save_button.type = "button";
    save_button.id = "bookmarks-menu-save";
    save_button.value = "save";
    save_button.title = "saves the address and port of the connect window under this name";

    save_row.onclick = function(event)
    {
        event.stopPropagation();
    };

    name_input.onkeydown = function(event)
    {
        if (event.key === "Enter")
        {
            head_menu__save_bookmark();
        }
    };

    save_button.onclick = function(event)
    {
        event.stopPropagation();
        head_menu__save_bookmark();
    };

    save_row.appendChild(name_input);
    save_row.appendChild(save_button);
    list.appendChild(save_row);
}

/**
 * @brief saves the form's server address and port under the entered bookmark name
 *
 * @return void
 */
function head_menu__save_bookmark()
{
    let name_input = document.getElementById("bookmarks-menu-name");

    connection__save_server_bookmark((name_input != null) ? name_input.value : "", document.getElementById("input-ip-address").value, document.getElementById("input-port-number").value);
}

/**
 * @brief loads a saved server and starts connecting when no connection exists
 *
 * @param number index -> the bookmark's index in the stored list
 *
 * @return void
 */
function head_menu__connect_to_bookmark(index)
{
    let bookmark = connection__read_server_bookmarks()[index];
    let select_element = document.getElementById("server-bookmark-select");

    if (bookmark == null)
    {
        return;
    }

    document.getElementById("input-ip-address").value = bookmark.host;
    document.getElementById("input-port-number").value = bookmark.port;
    document.getElementById("server-bookmark-name").value = bookmark.name;

    // the dropdown inside the window follows, as if the pick had been made there
    if (select_element != null)
    {
        select_element.value = String(index);
    }

    connection__request_connect("bookmark", { host: bookmark.host, port: bookmark.port });
    connection__show_connect_window();
}

/**
 * @brief deletes a bookmark and refreshes both bookmark lists
 *
 * @param number index -> the bookmark's index in the stored list
 *
 * @return void
 */
function head_menu__delete_bookmark(index)
{
    let bookmarks = connection__read_server_bookmarks();

    if (index < 0 || index >= bookmarks.length)
    {
        return;
    }

    bookmarks.splice(index, 1);
    connection__write_server_bookmarks(bookmarks);
    connection__render_server_bookmarks();
}

/**
 * @brief toggles the identity menu and positions it within the window
 *
 * @param object event -> the click event of the button
 *
 * @return void
 */
function head_menu__identity_button_onclick(event)
{
    let list = document.getElementById("identity-menu-list");
    let rect = event.currentTarget.getBoundingClientRect();
    let left = 0;
    let top = 0;

    // stop the page click
    event.stopPropagation();

    // open the list
    head_menu__toggle("identity-menu");

    // closed by this press
    if (document.getElementById("identity-menu").classList.contains("is-open") == false)
    {
        return;
    }

    // stay inside the window
    left = Math.max(4, Math.min(rect.left, utils__viewport_width() - list.offsetWidth * g_position_scale - 4));
    top = rect.bottom + 2;
    if (top + list.offsetHeight * g_position_scale > utils__viewport_height())
    {
        top = rect.top - list.offsetHeight * g_position_scale - 2;
    }

    // place the list
    list.style.left = utils__position_px(Math.round(left));
    list.style.top = utils__position_px(Math.round(top));
}

/**
 * @brief closes the identity menu and opens the selected import or export dialog
 *
 * @param object event -> the click event of the entry
 *
 * @return void
 */
function head_menu__identity_item_onclick(event)
{
    // close the list
    head_menu__close_all();

    // open the window
    if (event.currentTarget.id === "identity-menu-export")
    {
        UI.show_secret_identity_string_onclick(event);
    }
    else
    {
        UI.import_identity_button_onclick();
    }
}

// Shared desktop menus can be enabled by the stylesheet.
var head_menu_desktop_bar = null;
var head_menu_tree_observer = null;
var head_menu_output_volume = null;
var head_menu_popup_styles = new Map();

/**
 * @brief opens search in the visible chat panel
 */
function head_menu__open_chat_search()
{
    if (g_is_chat_hidden)
    {
        UI.hide_chat_container();
    }
    document.getElementById("chat-search").hidden = false;
    document.getElementById("chat-search-input").focus();
}

/**
 * @brief updates the toolbar and menu checks from the existing controls
 */
function head_menu__refresh_desktop_controls()
{
    if (head_menu_desktop_bar == null || head_menu_desktop_bar.hidden)
    {
        return;
    }
    const microphone = document.getElementById("toggle-microphone");
    for (const item of head_menu_desktop_bar.querySelectorAll('[data-control-target="toggle-microphone"]'))
    {
        item.setAttribute(item.closest("nav") ? "aria-checked" : "aria-pressed", String(!microphone.checked));
    }
    for (const item of head_menu_desktop_bar.querySelectorAll('[data-control-target="connections-menu-disconnect"], [data-control-target="enter-server-settings"]'))
    {
        item.disabled = !g_is_authenticated;
    }
    for (const item of head_menu_desktop_bar.querySelectorAll('[data-control-server-info]'))
    {
        item.disabled = !g_is_authenticated;
    }
    const filter = head_menu_desktop_bar.querySelector('[aria-label="Channel Filter"]');
    filter.setAttribute("aria-pressed", String(document.body.classList.contains("filter-empty-channels")));
    const layout = head_menu_desktop_bar.querySelector('[data-control-target="layout-edit-button"]');
    layout.disabled = !g_layout.grid_active || !g_is_authenticated;
    layout.setAttribute("aria-pressed", String(g_layout.edit_active));
    for (const input of document.querySelectorAll('input[type="range"]'))
    {
        utils__paint_range(input);
    }
}

/**
 * @brief moves focus through enabled menu actions
 *
 * @param KeyboardEvent event -> navigation key pressed inside the menu
 * @param HTMLElement container -> menu containing the available actions
 */
function head_menu__move_menu_focus(event, container)
{
    if (!["ArrowDown", "ArrowUp", "Home", "End"].includes(event.key) || event.target.matches('input[type="range"]'))
    {
        return;
    }
    const items = Array.from(container.querySelectorAll('[role="menuitem"], [role="menuitemcheckbox"], input[type="range"]')).filter(item => !item.disabled && item.getAttribute("aria-disabled") !== "true" && !item.hidden);
    if (items.length === 0)
    {
        return;
    }
    event.preventDefault();
    event.stopPropagation();
    const index = items.indexOf(document.activeElement);
    const next = event.key === "Home" ? 0 : event.key === "End" ? items.length - 1 : (index + (event.key === "ArrowDown" ? 1 : -1) + items.length) % items.length;
    items[next].focus();
}

/**
 * @brief opens an existing Lemon Chat control from a shared desktop menu
 *
 * @param string id -> ID of the control to activate
 * @param HTMLElement anchor -> positions the resulting popup below this element when provided
 */
function head_menu__invoke_control(id, anchor)
{
    const target = document.getElementById(id);
    if (target == null)
    {
        return;
    }
    if (id === "connections-menu-disconnect")
    {
        head_menu__close_all();
        head_menu__toggle("connections-menu");
    }
    target.click();
    const popups = {
        "choose-theme-button": "choose-theme-button-list",
        "bookmarks-menu-button": "bookmarks-menu-list",
        "show-secret-identity-string": "identity-menu-list",
        "connections-menu-disconnect": "connections-menu-list"
    };
    const popup = document.getElementById(popups[id]);
    if (popup != null && anchor != null)
    {
        if (!head_menu_popup_styles.has(popup))
        {
            head_menu_popup_styles.set(popup, [popup.style.position, popup.style.left, popup.style.top, popup.style.zIndex]);
        }
        const bounds = anchor.getBoundingClientRect();
        popup.style.position = "fixed";
        popup.style.left = utils__position_px(bounds.left);
        popup.style.top = utils__position_px(bounds.bottom);
        popup.style.zIndex = "100001";
    }
}

/**
 * @brief installs theme controls once and restores the ordinary layout when leaving the theme
 */
function head_menu__apply_layout()
{
    const active = getComputedStyle(document.body).getPropertyValue("--desktop-controls").trim() === "1";
    document.body.toggleAttribute("data-desktop-controls", active);
    if (active)
    {
        document.body.setAttribute("data-desktop-controls", "true");
    }
    if (head_menu_desktop_bar == null && active)
    {
        head_menu_desktop_bar = document.createElement("div");
        head_menu_desktop_bar.id = "desktop-menu-bar";
        const menus = document.createElement("nav");
        menus.setAttribute("aria-label", "Application menu");
        const proxy = id =>
        {
            const action = button => head_menu__invoke_control(id, button);
            action.target = id;
            return action;
        };
        const menu_definitions = [
            ["Server", [["Connect...", proxy("connections-menu-connect"), "applications-internet"], null, ["Disconnect", proxy("connections-menu-disconnect")], ["Information", () => server_info__open(), "Information-icon"], ["Search...", head_menu__open_chat_search, "magnifier"], null, ["Bookmarks", proxy("bookmarks-menu-button")], ["Server settings", proxy("enter-server-settings")], ["Server groups", proxy("groups-menu-button")]]],
            ["Self", [["Mute Self", proxy("toggle-microphone")], ["Identity...", proxy("show-secret-identity-string")], ["Attach picture...", proxy("choose_image_input")], ["Attach file...", proxy("choose-file-input")], ["Share video...", proxy("video-stream-button")]]],
            ["Configure", [["Settings", proxy("local-settings-button")], ["Themes", proxy("choose-theme-button")], ["Show / hide chat", proxy("hide-chat-button")], ["Clear chat", proxy("clear-chat-button")], ["Sound effects", proxy("sound-effects-button")], ["Client log", proxy("show-hide-log-button")]]],
            ["Help", [["Permission help", () =>
                {
                    groups__open();
                    const help = Array.from(document.querySelectorAll("#groups-dialog button")).find(button => button.textContent === "Permission help");
                    if (help != null)
                    {
                        help.click();
                    }
            }], ["About Lemon Chat", () => utils__custom_alert("Lemon Chat provides channel chat, private messages, voice and media sharing.")]]]
        ];
        for (const [title, entries] of menu_definitions)
        {
            const menu = document.createElement("details");
            const summary = document.createElement("summary");
            summary.textContent = title;
            menu.appendChild(summary);
            const list = document.createElement("div");
            list.className = "desktop-menu";
            list.setAttribute("role", "menu");
            for (const entry of entries)
            {
                if (entry == null)
                {
                    const separator = document.createElement("hr");
                    separator.setAttribute("role", "separator");
                    list.appendChild(separator);
                    continue;
                }
                const [label, action, icon] = entry;
                const button = document.createElement("button");
                button.type = "button";
                button.textContent = label;
                button.setAttribute("role", "menuitem");
                button.dataset.controlTarget = action.target || "";
                if (icon != null)
                {
                    button.style.backgroundImage = "var(--desktop-icon-" + icon + ")";
                }
                if (label === "Information")
                {
                    button.dataset.controlServerInfo = "true";
                }
                if (action.target === "toggle-microphone")
                {
                    button.setAttribute("role", "menuitemcheckbox");
                }
                button.onclick = event =>
                {
                    event.stopPropagation();
                    menu.open = false;
                    action(summary);
                };
                list.appendChild(button);
            }
            menu.appendChild(list);
            list.onkeydown = event => head_menu__move_menu_focus(event, list);
            menu.onkeydown = event =>
            {
                if (event.key === "ArrowLeft" || event.key === "ArrowRight")
                {
                    event.preventDefault();
                    const siblings = Array.from(menus.children);
                    const index = siblings.indexOf(menu);
                    const next = siblings[(index + (event.key === "ArrowRight" ? 1 : -1) + siblings.length) % siblings.length];
                    const next_summary = next.querySelector("summary");
                    const was_open = menu.open;
                    menu.open = false;
                    next_summary.focus();
                    if (was_open)
                    {
                        next_summary.click();
                        next.querySelector("button:not(:disabled)")?.focus();
                    }
                }
            };
            summary.onclick = () =>
            {
                for (const button of list.querySelectorAll("[data-control-target]"))
                {
                    const target = document.getElementById(button.dataset.controlTarget);
                    button.disabled = target != null && (target.disabled || target.classList.contains("is-disabled"));
                }
                head_menu__refresh_desktop_controls();
                for (const other of menus.querySelectorAll("details"))
                {
                    if (other !== menu)
                    {
                        other.open = false;
                    }
                }
            };
            summary.onmouseenter = () =>
            {
                if (!menu.open && menus.querySelector("details[open]") != null)
                {
                    summary.click();
                }
            };
            summary.onkeydown = event =>
            {
                if (event.key === "ArrowDown" || event.key === "ArrowUp")
                {
                    event.preventDefault();
                    if (!menu.open)
                    {
                        summary.click();
                    }
                    const buttons = Array.from(list.querySelectorAll("button:not(:disabled)"));
                    (event.key === "ArrowDown" ? buttons[0] : buttons.at(-1))?.focus();
                }
            };
            menus.appendChild(menu);
        }
        head_menu_desktop_bar.appendChild(menus);
        const toolbar = document.createElement("div");
        toolbar.id = "desktop-toolbar";
        toolbar.setAttribute("role", "toolbar");
        toolbar.setAttribute("aria-label", "Voice and channel controls");
        const tools = [
            ["Connect", "applications-internet", proxy("connections-menu-connect")],
            ["Information", "Information-icon", () => server_info__open()],
            null,
            ["Mute Self", "audio-input-microphone", proxy("toggle-microphone")],
            ["Toggle playback audio", "self-undeafened", button =>
                {
                    if (g_audio_player_gain_node == null)
                    {
                        return;
                    }
                    if (head_menu_output_volume == null)
                    {
                        head_menu_output_volume = g_audio_player_gain_node.gain.value;
                        g_audio_player_gain_node.gain.value = 0;
                    }
                    else
                    {
                        g_audio_player_gain_node.gain.value = head_menu_output_volume;
                        head_menu_output_volume = null;
                    }
                    button.setAttribute("aria-pressed", String(head_menu_output_volume != null));
            }],
            ["Record (not available in Lemon Chat)", "media-record", null],
            null,
            ["Chat", "self-comment", () =>
                {
                    if (g_is_chat_hidden)
                    {
                        UI.hide_chat_container();
                    }
                    document.getElementById("chat-input-container-text-input").focus();
            }],
            null,
            ["Settings", "config-basic", proxy("local-settings-button")],
            ["Rearrange panels", "panel-layout", proxy("layout-edit-button")],
            null,
            ["Channel Filter", "filter-off", button =>
                {
                    const filtered = document.body.classList.toggle("filter-empty-channels");
                    button.setAttribute("aria-pressed", String(filtered));
                    channel_tree__mark_empty_channels();
            }],
            null,
            ["Search", "magnifier", head_menu__open_chat_search]
        ];
        for (const tool of tools)
        {
            if (tool == null)
            {
                const separator = document.createElement("span");
                separator.className = "desktop-toolbar-separator";
                toolbar.appendChild(separator);
                continue;
            }
            const [title, icon, action] = tool;
            const button = document.createElement("button");
            button.type = "button";
            button.title = title;
            button.setAttribute("aria-label", title);
            button.style.backgroundImage = "var(--desktop-icon-" + icon + ")";
            button.disabled = action == null;
            button.dataset.controlTarget = action?.target || "";
            if (title === "Information")
            {
                button.dataset.controlServerInfo = "true";
            }
            button.onclick = event =>
            {
                event.stopPropagation();
                if (action != null)
                {
                    action(button);
                    head_menu__refresh_desktop_controls();
                }
            };
            if (title === "Mute Self")
            {
                button.className = "desktop-microphone";
            }
            toolbar.appendChild(button);
        }
        head_menu_desktop_bar.appendChild(toolbar);
        document.getElementById("body-container").prepend(head_menu_desktop_bar);
        document.getElementById("toggle-microphone").addEventListener("change", head_menu__refresh_desktop_controls);
        g_connection_status_listeners.push(head_menu__refresh_desktop_controls);
        layout__init_panel_splitter(
        {
            id: "chat-panel-divider",
            panel_id: "space-devider2",
            container_id: "communication-system-container",
            width_property: "--chat-panel-width",
            label: "Chat panel width"
        });
        document.addEventListener("click", event =>
        {
            if (!head_menu_desktop_bar.contains(event.target))
            {
                for (const menu of menus.querySelectorAll("details"))
                {
                    menu.open = false;
                }
            }
        });
        document.addEventListener("keydown", event =>
        {
            if (event.key === "Escape")
            {
                for (const menu of menus.querySelectorAll("details"))
                {
                    if (menu.open)
                    {
                        menu.open = false;
                        menu.querySelector("summary").focus();
                    }
                }
                if (document.body.hasAttribute("data-desktop-controls"))
                {
                    UI.delete_contextmenus(true);
                }
            }
            if (document.body.hasAttribute("data-desktop-controls") && event.ctrlKey && event.key.toLowerCase() === "f")
            {
                event.preventDefault();
                head_menu__open_chat_search();
            }
        });
        head_menu_tree_observer = new MutationObserver(channel_tree__mark_empty_channels);
    }
    if (head_menu_desktop_bar != null)
    {
        head_menu_desktop_bar.hidden = !active;
        document.getElementById("chat-panel-divider").hidden = !active;
        head_menu_tree_observer.disconnect();
        if (active)
        {
            head_menu_tree_observer.observe(document.getElementById("channel-list-container"), { childList: true, subtree: true });
            channel_tree__mark_empty_channels();
            head_menu__refresh_desktop_controls();
        }
        else
        {
            for (const [popup, values] of head_menu_popup_styles)
            {
                [popup.style.position, popup.style.left, popup.style.top, popup.style.zIndex] = values;
            }
            head_menu_popup_styles.clear();
        }
    }
}
