// In-game news: the notices in the game's main menu (carousel + pop-ups), editable from the admin page.
//
// The game downloads two title-storage tables for them:
//   UIMessageInterface/NewNotices.json               one row per notice (title, message, colours, picture, priority, dates)
//   UIMessageInterface/DT_GlobalNoticeControl.json   how fast the carousel turns, how often pop-ups show, pop-ups on/off
// The host edits a short list (title, message, picture, priority, dates, title colour). Each saved notice is written as
// a copy of a template row from the original file with only those fields changed, so every field the game expects is
// still there. Nothing saved = the original files are served untouched. Saved edits live in <data>/ingame-news.json.
import { existsSync, readFileSync, writeFileSync, renameSync } from 'node:fs';
import { join } from 'node:path';

export const NOTICES = 'UIMessageInterface/NewNotices.json';
export const NOTICE_CONTROL = 'UIMessageInterface/DT_GlobalNoticeControl.json';
export const PRIORITY = { ESNP_High: 'High', ESNP_Medium: 'Normal', ESNP_Low: 'Low' };
export const MAX = { notices: 12, title: 120, message: 1500 };

const parse = buf => { try { return JSON.parse(String(buf).replace(/^﻿/, '')); } catch { return null; } };
// The game reads these tables as ASCII: anything else goes out as a \u escape (else it shows '?' per byte).
const gameJson = rows => JSON.stringify(rows, null, '\t').replace(/[\u0080-￿]/g, ch => '\\u' + ch.charCodeAt(0).toString(16).padStart(4, '0')).replace(/\n/g, '\r\n');
const tidy = (v, max) => String(v ?? '').replace(/\r\n?/g, '\n').replace(/[\u0000-\u0009\u000b-\u001f\u007f]/g, '').trim().slice(0, max);
const isGameText = s => /^(LOCTABLE|NSLOCTEXT)\(/.test(String(s || '').trim());

const colourHex = c => '#' + ['R', 'G', 'B'].map(k => Math.round(Math.min(1, Math.max(0, Number(c?.[k]) || 0)) * 255).toString(16).padStart(2, '0')).join('');
const hexColour = (hex, keep) => {
    const m = /^#([0-9a-f]{6})$/i.exec(String(hex || ''));
    if (!m) return keep;
    const n = parseInt(m[1], 16);
    return { R: (n >> 16 & 255) / 255, G: (n >> 8 & 255) / 255, B: (n & 255) / 255, A: 1 };
};
const dateIso = d => d && d.Year ? new Date(Date.UTC(d.Year, (d.Month || 1) - 1, d.Day || 1, d.Time?.Hour || 0, d.Time?.Minute || 0)).toISOString() : '';
const isoDate = (iso, keep) => {
    const t = Date.parse(iso);
    if (!Number.isFinite(t)) return keep;
    const d = new Date(t);
    return { Year: d.getUTCFullYear(), Month: d.getUTCMonth() + 1, Day: d.getUTCDate(), Time: { Hour: d.getUTCHours(), Minute: d.getUTCMinutes() } };
};

// readOriginal(name) -> Buffer | null: the title-storage file as it is on disk (built-in or the host's own copy).
export function makeIngameNews({ dataDir, dir, readOriginal, log = () => {} }) {
    const file = join(dataDir, 'ingame-news.json');
    const pictures = (() => {
        try { return JSON.parse(readFileSync(join(dir, 'defaults', 'notice-pictures.json'), 'utf8')); } catch { return []; }
    })();
    let saved = null;
    try { if (existsSync(file)) saved = JSON.parse(readFileSync(file, 'utf8')); } catch (e) { log('warn', 'ingame-news.json unreadable - serving the original notices', { error: e.message }); }

    const originalRows = () => { const r = parse(readOriginal(NOTICES)); return Array.isArray(r) ? r : []; };
    const originalControl = () => { const r = parse(readOriginal(NOTICE_CONTROL)); return Array.isArray(r) && r[0] ? r[0] : null; };

    // A row of the game's table as the editor shows it. The game's own (translated) text stays a reference.
    const asItem = row => ({
        id: String(row.Name || ''), on: true,
        title: isGameText(row.NoticeTitle) ? '' : String(row.NoticeTitle ?? ''), titleIsGame: isGameText(row.NoticeTitle),
        message: isGameText(row.DisplayMessage) ? '' : String(row.DisplayMessage ?? ''), messageIsGame: isGameText(row.DisplayMessage),
        colour: colourHex(row.TitleTextColor), picture: String(row.BackgroundImage || ''),
        priority: PRIORITY[row.NoticePriority] ? row.NoticePriority : 'ESNP_Medium',
        from: dateIso(row.NoticeDateRange?.StartDate), until: dateIso(row.NoticeDateRange?.EndDate) });

    function view() {
        const ctl = originalControl();
        const originals = originalRows().map(asItem);
        return { available: originals.length > 0, edited: !!saved, savedAt: saved?.at ?? null,
            items: saved ? saved.items : originals, originals,
            settings: saved ? saved.settings : { carouselSec: Number(ctl?.NoticesCarouselRotationInterval) || 3, popupEveryHours: Number(ctl?.NoticesPopupInterval) || 24, popups: ctl?.bCanShowPopupNotices !== false },
            pictures, priorities: PRIORITY, max: MAX };
    }

    // Cleans what the admin page sent. Returns { items, settings } or { error }.
    function check(body) {
        const list = Array.isArray(body?.items) ? body.items : null;
        if (!list) return { error: 'No notices sent' };
        if (list.length > MAX.notices) return { error: `At most ${MAX.notices} notices` };
        const okPictures = new Set([...pictures.map(p => p.path), ...originalRows().map(r => String(r.BackgroundImage || ''))]);
        const originalIds = new Map(originalRows().map(r => [String(r.Name), r]));
        const used = new Set(), items = [];
        for (const [i, n] of list.entries()) {
            const at = `Notice ${i + 1}`;
            let id = String(n?.id || '').replace(/[^A-Za-z0-9_]/g, '').slice(0, 40) || `NEWS_${i + 1}`;
            while (used.has(id)) id += '_';
            used.add(id);
            const orig = originalIds.get(id);
            // Keeping the game's own text is allowed only for a notice that came from the original file.
            const titleIsGame = !!(n?.titleIsGame && orig && isGameText(orig.NoticeTitle));
            const messageIsGame = !!(n?.messageIsGame && orig && isGameText(orig.DisplayMessage));
            const title = titleIsGame ? '' : tidy(n?.title, MAX.title), message = messageIsGame ? '' : tidy(n?.message, MAX.message);
            if (!titleIsGame && !title) return { error: `${at}: write a title` };
            if (!messageIsGame && !message) return { error: `${at}: write a message` };
            const picture = String(n?.picture || '');
            if (!okPictures.has(picture)) return { error: `${at}: pick a picture from the list` };
            const from = Date.parse(n?.from), until = Date.parse(n?.until);
            if (Number.isFinite(from) && Number.isFinite(until) && until <= from) return { error: `${at}: it ends before it starts` };
            items.push({ id, on: n?.on !== false, title, titleIsGame, message, messageIsGame,
                colour: /^#[0-9a-f]{6}$/i.test(n?.colour) ? n.colour.toLowerCase() : '#fd9b12', picture,
                priority: PRIORITY[n?.priority] ? n.priority : 'ESNP_Medium',
                from: Number.isFinite(from) ? new Date(from).toISOString() : '', until: Number.isFinite(until) ? new Date(until).toISOString() : '' });
        }
        const s = body?.settings || {};
        const settings = { carouselSec: Math.min(60, Math.max(2, Math.round(Number(s.carouselSec) || 3))),
            popupEveryHours: Math.min(168, Math.max(1, Math.round(Number(s.popupEveryHours) || 24))), popups: s.popups !== false };
        return { items, settings };
    }

    function persist() {
        // Always a fresh temp file renamed over the old one - never "check it exists, then write" (file-system race).
        const tmp = file + '.tmp';
        writeFileSync(tmp, saved ? JSON.stringify(saved, null, 2) : 'null', { flag: 'w' });
        renameSync(tmp, file);
    }

    return {
        view,
        save(body) {
            if (!originalRows().length) return { error: `${NOTICES} is missing from title storage` };
            const r = check(body);
            if (r.error) return r;
            saved = { at: new Date().toISOString(), items: r.items, settings: r.settings };
            persist();
            return { shown: r.items.filter(i => i.on).length };
        },
        reset() { saved = null; persist(); return { reset: true }; },
        // The file content to serve instead of the one on disk, or null (serve the original).
        override(name) {
            if (!saved) return null;
            if (name === NOTICES) {
                const rows = originalRows();
                if (!rows.length) return null;
                const byId = new Map(rows.map(r => [String(r.Name), r]));
                const out = saved.items.filter(i => i.on).map(i => {
                    const row = structuredClone(byId.get(i.id) || rows[0]);
                    row.Name = i.id;
                    if (!i.titleIsGame) row.NoticeTitle = i.title;
                    if (!i.messageIsGame) row.DisplayMessage = i.message;
                    if (colourHex(row.TitleTextColor) !== i.colour) row.TitleTextColor = hexColour(i.colour, row.TitleTextColor);
                    row.BackgroundImage = i.picture;
                    row.CarouselImage = i.picture;
                    row.NoticePriority = i.priority;
                    row.NoticeDateRange = { StartDate: isoDate(i.from, row.NoticeDateRange?.StartDate), EndDate: isoDate(i.until, row.NoticeDateRange?.EndDate) };
                    return row;
                });
                return Buffer.from(gameJson(out), 'utf8');
            }
            if (name === NOTICE_CONTROL) {
                const ctl = originalControl();
                if (!ctl) return null;
                const c = structuredClone(ctl);
                c.NoticesCarouselRotationInterval = saved.settings.carouselSec;
                c.NoticesPopupInterval = saved.settings.popupEveryHours;
                c.bCanShowPopupNotices = saved.settings.popups;
                return Buffer.from(gameJson([c]), 'utf8');
            }
            return null;
        },
    };
}
