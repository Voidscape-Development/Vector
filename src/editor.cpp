// Animation editor dock: element tree, click-to-pick preview and a timeline that holds the preset clips
// (intro / emphasis / outro) and custom keyframe tracks of the selected Vector source. Every edit is
// written back to the source's settings, so the source, its properties and the dock stay in sync.
#include <QtWidgets> // before libobs: its SIMD shims clash with the compiler intrinsics Qt pulls in

#include "api.hpp"

#include <obs-frontend-api.h>
#include <obs.hpp>

#include <cmath>
#include <set>

namespace vector {
using namespace svg;

static QString T(const char *k)
{
	return QString::fromUtf8(obs_module_text(k));
}

static const char *dock_id = "vector_animation_editor";
class Editor;
static Editor *editor = nullptr;

// Fits the document into the widget, outlines the selection and reports clicks in document coordinates.
class Preview : public QWidget {
public:
	QImage image;
	std::vector<QRectF> boxes;
	double doc_w = 1, doc_h = 1;
	std::function<void(double, double)> picked;

	QRectF target() const
	{
		double k = std::min(width() / doc_w, height() / doc_h);
		return {(width() - doc_w * k) / 2, (height() - doc_h * k) / 2, doc_w * k, doc_h * k};
	}
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), QColor(30, 30, 34));
		QRectF r = target();
		p.fillRect(r, QBrush(QColor(60, 60, 66), Qt::Dense5Pattern));
		p.drawImage(r, image);
		p.setPen(QPen(QColor(0, 170, 255), 1.5, Qt::DashLine));
		double k = r.width() / doc_w;
		for (auto &b : boxes)
			p.drawRect(QRectF(r.x() + b.x() * k, r.y() + b.y() * k, b.width() * k, b.height() * k));
	}
	void mousePressEvent(QMouseEvent *e) override
	{
		QRectF r = target();
		QPointF pos = e->position();
		if (picked && r.contains(pos))
			picked((pos.x() - r.x()) / r.width() * doc_w, (pos.y() - r.y()) / r.height() * doc_h);
	}
};

class TimelineView : public QWidget {
public:
	explicit TimelineView(Editor *e) : ed(e)
	{
		setMouseTracking(true);
		setFocusPolicy(Qt::ClickFocus);
	}
	QSize sizeHint() const override;
	QSize minimumSizeHint() const override { return {300, sizeHint().height()}; }
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void mouseDoubleClickEvent(QMouseEvent *e) override;
	void contextMenuEvent(QContextMenuEvent *e) override;

private:
	static constexpr int head = 160, row_h = 22, ruler = 20;
	enum { None, Scrub, KeyMove, ClipMove, ClipSize } drag = None;
	Editor *ed;
	int drag_row = -1;
	double grab = 0, frozen = 0;

	double span() const;
	double x_of(double t) const { return head + t * (width() - head - 12) / span(); }
	double t_of(double x) const { return std::max(0.0, (x - head) * span() / std::max(1, width() - head - 12)); }
	int row_at(double y) const { return y < ruler ? -1 : int(y - ruler) / row_h; }
	int key_at(int track, double x) const;
	bool clip_range(int row, double &a, double &b) const;
};

class Editor : public QWidget {
public:
	Editor();
	void attach(obs_source_t *src);
	void sync();
	void reload();
	void render();
	void commit();
	void scrub(double t);
	void select(const QString &sel);
	void add_key(int track, double t);
	void delete_key();
	void key_selected(int track, int key);
	void stop();

	double base_end() const
	{
		auto &l = presets.loop;
		return std::max(keys.length,
				presets.intro_end() +
					(l.on() ? l.delay + l.duration * std::max(1.0, presets.loop_count) : 0));
	}
	double outro_start() const { return presets.hold > 0 ? presets.intro_end() + presets.hold : base_end(); }
	double span() const
	{
		return std::max(1.0,
				std::max(base_end(), presets.outro.on() ? outro_start() + presets.outro.duration : 0));
	}
	std::string value_at(const std::string &target, const std::string &prop, double t) const;

	Timeline presets;
	Keyframes keys;
	double t = 0;
	int sel_track = -1, sel_key = -1;

private:
	void rebuild_tree();
	void follow_selection();

	OBSWeakSource weak;
	std::string text;
	Options opts;
	uint64_t version = UINT64_MAX;
	std::unique_ptr<Model> model;
	bool playing = false;
	QElapsedTimer clock;
	QTimer poll, ticker;

	QLabel *name, *time;
	QLineEdit *selector, *value;
	QComboBox *prop, *easing;
	QTreeWidget *tree;
	Preview *preview;
	TimelineView *timeline;
	QPushButton *play, *color;
	QDoubleSpinBox *length;
	QCheckBox *loop;
};

/* ------------------------------------------------------------- timeline -- */

static const Clip &clip_of(const Timeline &tl, int row)
{
	return row == 0 ? tl.intro : row == 1 ? tl.loop : tl.outro;
}

double TimelineView::span() const
{
	return drag == None ? ed->span() * 1.1 : frozen;
}

QSize TimelineView::sizeHint() const
{
	return {600, ruler + row_h * int(3 + ed->keys.tracks.size()) + 4};
}

bool TimelineView::clip_range(int row, double &a, double &b) const
{
	const Timeline &tl = ed->presets;
	const Clip &c = clip_of(tl, row);
	a = row == 0 ? c.delay : row == 1 ? tl.intro_end() + c.delay : ed->outro_start();
	b = a + c.duration;
	return c.on();
}

int TimelineView::key_at(int track, double x) const
{
	auto &keys = ed->keys.tracks[track].keys;
	for (int i = 0; i < (int)keys.size(); i++)
		if (std::abs(x_of(keys[i].t) - x) <= 6)
			return i;
	return -1;
}

void TimelineView::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.fillRect(rect(), QColor(36, 36, 40));
	p.fillRect(0, 0, head, height(), QColor(44, 44, 50));
	// Ruler with a tick spacing of at least 50 px.
	double step = 0.1;
	for (double s : {0.1, 0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 30.0, 60.0})
		if ((step = s) * (width() - head) / span() >= 50)
			break;
	p.setPen(QColor(150, 150, 160));
	for (double s = 0; s <= span(); s += step) {
		p.drawLine(QPointF(x_of(s), ruler - 6), QPointF(x_of(s), ruler));
		p.drawText(QPointF(x_of(s) + 3, ruler - 7), QString::number(s, 'g', 4));
	}
	auto label = [&](int row, const QString &s) {
		p.setPen(QColor(220, 220, 225));
		QRect r(6, ruler + row * row_h, head - 10, row_h);
		p.drawText(r, Qt::AlignVCenter | Qt::AlignLeft,
			   p.fontMetrics().elidedText(s, Qt::ElideMiddle, r.width()));
		p.setPen(QColor(55, 55, 62));
		p.drawLine(0, r.bottom() + 1, width(), r.bottom() + 1);
	};
	static const QColor colors[] = {QColor(80, 170, 110), QColor(80, 130, 210), QColor(210, 130, 70)};
	static const char *titles[] = {"Intro", "Emphasis", "Outro"};
	for (int row = 0; row < 3; row++) {
		const Clip &c = clip_of(ed->presets, row);
		auto &list = row == 1 ? emphasis_presets() : entrance_presets();
		QString preset = T("Preset.None");
		for (auto &pr : list)
			if (c.preset == pr.id)
				preset = T(pr.label);
		label(row, T(titles[row]) + ": " + preset);
		double a, b;
		if (!clip_range(row, a, b))
			continue;
		double y = ruler + row * row_h + 3;
		if (row == 1) { // repeats of the emphasis loop, faded
			double count = ed->presets.loop_count > 0 ? ed->presets.loop_count : 1e9;
			for (double s = b, i = 1; i < count && s < span(); s += c.duration, i++)
				p.fillRect(QRectF(x_of(s), y, x_of(s + c.duration) - x_of(s) - 1, row_h - 6),
					   QColor(80, 130, 210, 70));
		}
		QRectF bar(x_of(a), y, std::max(4.0, x_of(b) - x_of(a)), row_h - 6);
		p.setBrush(colors[row]);
		p.setPen(row == 2 && ed->presets.hold <= 0 ? QPen(Qt::white, 1, Qt::DashLine) : Qt::NoPen);
		p.drawRoundedRect(bar, 3, 3);
	}
	auto &tracks = ed->keys.tracks;
	for (int i = 0; i < (int)tracks.size(); i++) {
		int row = 3 + i;
		QString prop = QString::fromStdString(tracks[i].prop);
		for (auto &pr : track_props())
			if (tracks[i].prop == pr.id)
				prop = T(pr.label);
		if (i == ed->sel_track)
			p.fillRect(0, ruler + row * row_h, width(), row_h, QColor(60, 60, 75));
		label(row, QString::fromStdString(tracks[i].target) + "  ·  " + prop);
		double y = ruler + row * row_h + row_h / 2.0;
		auto &keys = tracks[i].keys;
		p.setPen(QPen(QColor(120, 120, 135), 2));
		if (keys.size() > 1)
			p.drawLine(QPointF(x_of(keys.front().t), y), QPointF(x_of(keys.back().t), y));
		for (int k = 0; k < (int)keys.size(); k++) {
			double x = x_of(keys[k].t);
			QPolygonF d({{x, y - 6}, {x + 6, y}, {x, y + 6}, {x - 6, y}});
			bool sel = i == ed->sel_track && k == ed->sel_key;
			p.setPen(QPen(sel ? Qt::white : QColor(20, 20, 20), 1));
			p.setBrush(sel ? QColor(255, 200, 60) : QColor(230, 230, 235));
			p.drawPolygon(d);
		}
	}
	p.setPen(QPen(QColor(255, 70, 70), 1.5));
	p.drawLine(QPointF(x_of(ed->t), 0), QPointF(x_of(ed->t), height()));
	double end = x_of(ed->keys.length);
	p.setPen(QPen(QColor(255, 255, 255, 90), 1, Qt::DotLine));
	p.drawLine(QPointF(end, ruler), QPointF(end, height()));
}

void TimelineView::mousePressEvent(QMouseEvent *e)
{
	double x = e->position().x(), y = e->position().y(), t = t_of(x);
	int row = row_at(y), track = row - 3;
	frozen = span();
	if (e->button() != Qt::LeftButton)
		return;
	if (row < 0) {
		drag = Scrub;
		ed->scrub(t);
	} else if (row < 3) {
		double a, b;
		if (x > head && clip_range(row, a, b)) {
			drag = std::abs(x - x_of(b)) <= 6 ? ClipSize : x >= x_of(a) && x <= x_of(b) ? ClipMove : None;
			drag_row = row;
			grab = t - a;
		}
	} else if (track < (int)ed->keys.tracks.size()) {
		int k = x > head ? key_at(track, x) : -1;
		ed->key_selected(track, k);
		if (k >= 0)
			drag = KeyMove;
		else if (x > head) {
			drag = Scrub;
			ed->scrub(t);
		}
	}
	update();
}

void TimelineView::mouseMoveEvent(QMouseEvent *e)
{
	double t = t_of(e->position().x());
	if (!(e->modifiers() & Qt::ShiftModifier))
		t = std::round(t * 20) / 20; // snap to 50 ms; hold Shift for free movement
	Timeline &tl = ed->presets;
	switch (drag) {
	case Scrub:
		ed->scrub(t_of(e->position().x()));
		return;
	case KeyMove:
		ed->keys.tracks[ed->sel_track].keys[ed->sel_key].t = t;
		break;
	case ClipMove:
		if (drag_row == 0)
			tl.intro.delay = std::max(0.0, t - grab);
		else if (drag_row == 1)
			tl.loop.delay = std::max(0.0, t - grab - tl.intro_end());
		else
			tl.hold = std::max(0.05, t - grab - tl.intro_end());
		break;
	case ClipSize: {
		double a, b;
		clip_range(drag_row, a, b);
		const_cast<Clip &>(clip_of(tl, drag_row)).duration = std::max(0.05, t - a);
		break;
	}
	default:
		return;
	}
	ed->reload();
}

void TimelineView::mouseReleaseEvent(QMouseEvent *)
{
	auto d = drag;
	drag = None;
	if (d == KeyMove) { // keep keys ordered; follow the moved key
		auto &keys = ed->keys.tracks[ed->sel_track].keys;
		Key moved = keys[ed->sel_key];
		std::stable_sort(keys.begin(), keys.end(), [](auto &a, auto &b) { return a.t < b.t; });
		for (int i = 0; i < (int)keys.size(); i++)
			if (keys[i].t == moved.t && keys[i].value == moved.value)
				ed->sel_key = i;
	}
	if (d == KeyMove || d == ClipMove || d == ClipSize)
		ed->commit();
	updateGeometry();
	update();
}

void TimelineView::mouseDoubleClickEvent(QMouseEvent *e)
{
	int track = row_at(e->position().y()) - 3;
	if (track >= 0 && track < (int)ed->keys.tracks.size() && e->position().x() > head)
		ed->add_key(track, std::round(t_of(e->position().x()) * 20) / 20);
}

void TimelineView::contextMenuEvent(QContextMenuEvent *e)
{
	int row = row_at(e->pos().y()), track = row - 3;
	QMenu menu;
	if (row >= 0 && row < 3) {
		Clip &c = const_cast<Clip &>(clip_of(ed->presets, row));
		for (auto &pr : row == 1 ? emphasis_presets() : entrance_presets()) {
			QAction *a = menu.addAction(T(pr.label), [this, &c, id = std::string(pr.id)] {
				c.preset = id;
				ed->commit();
			});
			a->setCheckable(true);
			a->setChecked(c.preset == pr.id);
		}
	} else if (track >= 0 && track < (int)ed->keys.tracks.size()) {
		int k = key_at(track, e->pos().x());
		if (k >= 0) {
			ed->key_selected(track, k);
			QMenu *ease = menu.addMenu(T("Easing"));
			for (auto &pr : easings())
				ease->addAction(T(pr.label), [this, track, k, id = std::string(pr.id)] {
					ed->keys.tracks[track].keys[k].easing = id;
					ed->commit();
				});
			menu.addAction(T("Editor.DeleteKey"), [this] { ed->delete_key(); });
		}
		menu.addAction(T("Editor.DeleteTrack"), [this, track] {
			ed->keys.tracks.erase(ed->keys.tracks.begin() + track);
			ed->key_selected(-1, -1);
			ed->commit();
		});
	}
	if (!menu.isEmpty())
		menu.exec(e->globalPos());
	update();
}

/* --------------------------------------------------------------- editor -- */

Editor::Editor()
{
	name = new QLabel(T("Editor.NoSource"));
	selector = new QLineEdit;
	selector->setPlaceholderText(T("Editor.Selector"));
	prop = new QComboBox;
	for (auto &pr : track_props())
		prop->addItem(T(pr.label), pr.id);
	auto *add = new QPushButton(T("Editor.AddKey"));
	tree = new QTreeWidget;
	tree->setHeaderLabel(T("Editor.Elements"));
	preview = new Preview;
	preview->setMinimumSize(160, 120);
	timeline = new TimelineView(this);
	play = new QPushButton(T("Editor.Play"));
	time = new QLabel;
	length = new QDoubleSpinBox;
	length->setRange(0.1, 600);
	length->setValue(keys.length);
	length->setSuffix(" s");
	length->setPrefix(T("Editor.Length") + " ");
	loop = new QCheckBox(T("Editor.Loop"));
	value = new QLineEdit;
	value->setPlaceholderText(T("Editor.Value"));
	color = new QPushButton("…");
	color->setMaximumWidth(28);
	easing = new QComboBox;
	for (auto &pr : easings())
		easing->addItem(T(pr.label), QString::fromStdString(pr.id));

	auto *top = new QHBoxLayout;
	top->addWidget(name, 1);
	top->addWidget(selector, 2);
	top->addWidget(prop);
	top->addWidget(add);
	auto *split = new QSplitter(Qt::Horizontal);
	split->addWidget(tree);
	split->addWidget(preview);
	split->setStretchFactor(1, 3);
	auto *controls = new QHBoxLayout;
	for (QWidget *w : std::initializer_list<QWidget *>{play, time, length, loop})
		controls->addWidget(w);
	controls->addStretch();
	for (QWidget *w : std::initializer_list<QWidget *>{value, color, easing})
		controls->addWidget(w);
	auto *scroll = new QScrollArea;
	scroll->setWidget(timeline);
	scroll->setWidgetResizable(true);
	auto *vsplit = new QSplitter(Qt::Vertical);
	vsplit->addWidget(split);
	vsplit->addWidget(scroll);
	auto *layout = new QVBoxLayout(this);
	layout->addLayout(top);
	layout->addWidget(vsplit, 1);
	layout->addLayout(controls);

	preview->picked = [this](double x, double y) {
		if (!model)
			return;
		auto el = model->document()->elementFromPoint(float(x), float(y));
		std::string id = el.isNull() ? "" : el.getAttribute("id");
		select(id.empty() || id.starts_with("__vector") ? "" : QString::fromStdString("#" + id));
	};
	connect(tree, &QTreeWidget::itemClicked, this,
		[this](QTreeWidgetItem *item) { select("#" + item->data(0, Qt::UserRole).toString()); });
	connect(selector, &QLineEdit::editingFinished, this, [this] { render(); });
	connect(add, &QPushButton::clicked, this, [this] {
		std::string target = selector->text().trimmed().toStdString(),
			    p = prop->currentData().toString().toStdString();
		if (target.empty())
			return;
		auto &tracks = keys.tracks;
		auto it = std::find_if(tracks.begin(), tracks.end(),
				       [&](auto &tr) { return tr.target == target && tr.prop == p; });
		if (it == tracks.end()) {
			tracks.push_back({target, p, {}});
			it = tracks.end() - 1;
		}
		add_key(int(it - tracks.begin()), t);
	});
	connect(play, &QPushButton::clicked, this, [this] {
		playing = !playing;
		play->setText(T(playing ? "Editor.Pause" : "Editor.Play"));
		clock.restart();
		if (OBSSourceAutoRelease src = obs_weak_source_get_source(weak))
			source_seek(src, t, playing);
	});
	connect(length, &QDoubleSpinBox::editingFinished, this, [this] {
		keys.length = length->value();
		commit();
	});
	connect(loop, &QCheckBox::clicked, this, [this](bool on) {
		keys.loop = on;
		commit();
	});
	auto key = [this]() -> Key * {
		return sel_track >= 0 && sel_key >= 0 ? &keys.tracks[sel_track].keys[sel_key] : nullptr;
	};
	connect(value, &QLineEdit::editingFinished, this, [this, key] {
		if (Key *k = key(); k && k->value != value->text().toStdString()) {
			k->value = value->text().trimmed().toStdString();
			commit();
		}
	});
	connect(color, &QPushButton::clicked, this, [this, key] {
		Key *k = key();
		RGBA c{255, 255, 255, 255};
		if (!k || !parse_color(k->value, c))
			return;
		QColor q = QColorDialog::getColor(QColor(c.r, c.g, c.b, c.a), this, {}, QColorDialog::ShowAlphaChannel);
		if (!q.isValid() || !(k = key()))
			return;
		k->value = hex({uint8_t(q.red()), uint8_t(q.green()), uint8_t(q.blue()), uint8_t(q.alpha())},
			       q.alpha() < 255);
		key_selected(sel_track, sel_key);
		commit();
	});
	connect(easing, &QComboBox::activated, this, [this, key] {
		if (Key *k = key()) {
			k->easing = easing->currentData().toString().toStdString();
			commit();
		}
	});
	auto *del = new QShortcut(QKeySequence::Delete, timeline, nullptr, nullptr, Qt::WidgetShortcut);
	connect(del, &QShortcut::activated, this, [this] { delete_key(); });

	connect(&poll, &QTimer::timeout, this, [this] {
		follow_selection();
		sync();
	});
	poll.start(400);
	connect(&ticker, &QTimer::timeout, this, [this] {
		if (!playing || !isVisible())
			return;
		double next = t + clock.restart() / 1000.0;
		t = next >= span() ? (keys.loop || !presets.active() ? std::fmod(next, span()) : 0) : next;
		render();
	});
	ticker.start(16);
	key_selected(-1, -1);
}

void Editor::stop()
{
	poll.stop();
	ticker.stop();
	weak = nullptr;
	model.reset();
}

// Follows the first selected Vector source in the current scene.
void Editor::follow_selection()
{
	if (!isVisible())
		return;
	OBSSourceAutoRelease scene = obs_frontend_get_current_scene();
	obs_source_t *found = nullptr;
	obs_scene_enum_items(
		obs_scene_from_source(scene),
		[](obs_scene_t *, obs_sceneitem_t *item, void *p) {
			obs_source_t *src = obs_sceneitem_get_source(item);
			if (!obs_sceneitem_selected(item) || !is_vector_source(src))
				return true;
			*static_cast<obs_source_t **>(p) = src;
			return false;
		},
		&found);
	OBSSourceAutoRelease cur = obs_weak_source_get_source(weak);
	if (found && found != cur.Get())
		attach(found);
}

void Editor::attach(obs_source_t *src)
{
	weak = OBSGetWeakRef(src);
	name->setText(QString::fromUtf8(obs_source_get_name(src)));
	version = UINT64_MAX;
	text.clear();
	t = 0;
	key_selected(-1, -1);
	sync();
}

// Picks up changes made elsewhere (properties, file edits) whenever the source's spec version moves.
void Editor::sync()
{
	OBSSourceAutoRelease src = obs_weak_source_get_source(weak);
	std::string tx;
	Options o;
	uint64_t v;
	if (!src) {
		if (model) {
			model.reset();
			tree->clear();
			name->setText(T("Editor.NoSource"));
			render();
		}
		return;
	}
	if (!source_document(src, tx, o, v) || v == version)
		return;
	version = v;
	OBSDataAutoRelease s = obs_source_get_settings(src);
	presets = read_timeline(s);
	keys = read_keyframes(s);
	if (sel_track >= (int)keys.tracks.size() ||
	    (sel_track >= 0 && sel_key >= (int)keys.tracks[sel_track].keys.size()))
		key_selected(-1, -1);
	opts = o;
	length->setValue(keys.length);
	loop->setChecked(keys.loop);
	bool changed = tx != text;
	text = tx;
	if (changed)
		rebuild_tree();
	reload();
}

void Editor::reload()
{
	Options o = opts;
	o.timeline = presets;
	o.keys = keys;
	for (auto &tr : o.keys.tracks)
		std::stable_sort(tr.keys.begin(), tr.keys.end(), [](auto &a, auto &b) { return a.t < b.t; });
	std::string error;
	model = text.empty() ? nullptr : Model::load(text, o, error);
	if (model && presets.outro.on())
		model->set_outro(outro_start());
	timeline->updateGeometry();
	render();
}

void Editor::render()
{
	time->setText(QString::number(t, 'f', 2) + " s");
	timeline->update();
	preview->boxes.clear();
	if (!model) {
		preview->image = {};
		preview->update();
		return;
	}
	preview->doc_w = model->width;
	preview->doc_h = model->height;
	QRectF r = preview->target();
	double dpr = devicePixelRatioF();
	auto w = (uint32_t)std::clamp(r.width() * dpr, 1.0, 4096.0),
	     h = (uint32_t)std::clamp(r.height() * dpr, 1.0, 4096.0);
	if (auto f = model->render(t, w, h))
		preview->image =
			QImage(f->pixels.data(), int(w), int(h), int(w * 4), QImage::Format_ARGB32_Premultiplied).copy();
	std::string sel = selector->text().trimmed().toStdString();
	if (!sel.empty())
		for (auto &el : model->document()->querySelectorAll(sel)) {
			auto b = el.getGlobalBoundingBox();
			preview->boxes.emplace_back(b.x, b.y, b.w, b.h);
		}
	preview->update();
}

// Writes presets and tracks to the source settings; the source re-renders from them.
void Editor::commit()
{
	OBSSourceAutoRelease src = obs_weak_source_get_source(weak);
	if (!src)
		return;
	OBSDataAutoRelease d = obs_data_create();
	write_keyframes(d, keys);
	for (auto [c, pre] : {std::pair{&presets.intro, "intro"}, std::pair{&presets.loop, "loop"},
			      std::pair{&presets.outro, "outro"}}) {
		obs_data_set_string(d, (std::string(pre) + "_preset").c_str(), c->preset.c_str());
		obs_data_set_double(d, (std::string(pre) + "_duration").c_str(), c->duration);
		obs_data_set_double(d, (std::string(pre) + "_delay").c_str(), c->delay);
	}
	obs_data_set_double(d, "outro_hold", presets.hold);
	obs_source_update(src, d);
	key_selected(sel_track, sel_key);
	reload();
}

void Editor::scrub(double time)
{
	t = std::max(0.0, std::round(time * 100) / 100);
	playing = false;
	play->setText(T("Editor.Play"));
	if (OBSSourceAutoRelease src = obs_weak_source_get_source(weak))
		source_seek(src, t, false);
	render();
}

void Editor::select(const QString &sel)
{
	selector->setText(sel);
	tree->clearSelection();
	if (sel.startsWith("#"))
		for (auto *item : tree->findItems("*", Qt::MatchWildcard | Qt::MatchRecursive))
			if ("#" + item->data(0, Qt::UserRole).toString() == sel) {
				item->setSelected(true);
				tree->scrollToItem(item);
			}
	render();
}

// Current value of a property: the track's value at t, else the element's own attribute or a neutral default.
std::string Editor::value_at(const std::string &target, const std::string &p, double time) const
{
	for (auto &tr : keys.tracks)
		if (tr.target == target && tr.prop == p && !tr.keys.empty()) {
			const Key *k = &tr.keys.front();
			for (auto &key : tr.keys)
				if (key.t <= time)
					k = &key;
			return k->value;
		}
	if (p == "x" || p == "y" || p == "rotate")
		return "0";
	if (p == "scale")
		return "1";
	std::string v;
	if (auto els = model ? model->document()->querySelectorAll(target) : lunasvg::ElementList(); !els.empty())
		v = els.front().getAttribute(p);
	RGBA c;
	if (p == "opacity")
		return v.empty() ? "1" : v;
	return parse_color(v, c) && trim(v) != "transparent" ? v : "#ffffff";
}

void Editor::add_key(int track, double time)
{
	auto &tr = keys.tracks[track];
	std::string v = value_at(tr.target, tr.prop, time);
	auto it = std::find_if(tr.keys.begin(), tr.keys.end(), [&](auto &k) { return std::abs(k.t - time) < 1e-3; });
	if (it == tr.keys.end())
		it = tr.keys.insert(std::upper_bound(tr.keys.begin(), tr.keys.end(), time,
						     [](double v, const Key &k) { return v < k.t; }),
				    Key{time, v});
	key_selected(track, int(it - tr.keys.begin()));
	commit();
}

void Editor::delete_key()
{
	if (sel_track < 0 || sel_key < 0)
		return;
	auto &k = keys.tracks[sel_track].keys;
	k.erase(k.begin() + sel_key);
	key_selected(sel_track, -1);
	commit();
}

void Editor::key_selected(int track, int key)
{
	sel_track = track;
	sel_key = key;
	const Key *k = track >= 0 && key >= 0 ? &keys.tracks[track].keys[key] : nullptr;
	value->setEnabled(k);
	easing->setEnabled(k);
	color->setEnabled(k && (keys.tracks[track].prop == "fill" || keys.tracks[track].prop == "stroke"));
	value->setText(k ? QString::fromStdString(k->value) : "");
	if (k)
		easing->setCurrentIndex(std::max(0, easing->findData(QString::fromStdString(k->easing))));
	if (track >= 0)
		selector->setText(QString::fromStdString(keys.tracks[track].target));
	timeline->update();
}

// Element tree of the original document, with the same generated ids the model uses.
void Editor::rebuild_tree()
{
	static const std::set<std::string> hidden = {"defs",     "style",          "title",          "desc",
						     "metadata", "linearGradient", "radialGradient", "clipPath",
						     "mask",     "filter",         "pattern",        "marker",
						     "symbol",   "script"};
	tree->clear();
	pugi::xml_document xml;
	if (!xml.load_buffer(text.data(), text.size()))
		return;
	pugi::xml_node root = xml.child("svg");
	assign_ids(root);
	std::function<void(pugi::xml_node, QTreeWidgetItem *)> add = [&](pugi::xml_node n, QTreeWidgetItem *parent) {
		for (auto c : n.children()) {
			if (c.type() != pugi::node_element || hidden.contains(c.name()))
				continue;
			std::string id = c.attribute("id").value();
			auto *item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(tree);
			item->setText(0, QString::fromUtf8(c.name()) +
						 (id.starts_with("__p") ? "" : QString::fromStdString("  #" + id)));
			item->setData(0, Qt::UserRole, QString::fromStdString(id));
			add(c, item);
		}
	};
	add(root, nullptr);
	tree->expandAll();
}

/* ---------------------------------------------------------------- module -- */

void editor_load()
{
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	if (!main)
		return;
	editor = new Editor;
	if (!obs_frontend_add_dock_by_id(dock_id, obs_module_text("Editor.Title"), editor)) {
		delete editor;
		editor = nullptr;
		return;
	}
	obs_frontend_add_event_callback(
		[](obs_frontend_event e, void *) {
			if (e == OBS_FRONTEND_EVENT_EXIT && editor)
				editor->stop();
		},
		nullptr);
}

void editor_unload()
{
	editor = nullptr; // the frontend owns and deletes the dock
}

void open_editor(obs_source_t *src)
{
	if (!editor)
		return;
	editor->attach(src);
	for (QWidget *w = editor->parentWidget(); w; w = w->parentWidget())
		if (auto *dock = qobject_cast<QDockWidget *>(w)) {
			dock->show();
			dock->raise();
			break;
		}
}

} // namespace vector
