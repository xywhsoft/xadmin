ALTER TABLE content_form ADD COLUMN schema_version INTEGER NOT NULL DEFAULT 0;

CREATE TRIGGER content_form_schema_changed AFTER UPDATE OF schema_json ON content_form
WHEN NEW.schema_json IS NOT OLD.schema_json
BEGIN
  UPDATE content_form SET schema_version=OLD.schema_version+1 WHERE id=NEW.id;
END;

CREATE INDEX IF NOT EXISTS idx_form_definition_order ON content_form(update_time DESC,id DESC) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_form_submission_ip_time ON content_form_submission(ip,create_time DESC) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_form_submission_order ON content_form_submission(create_time DESC,id DESC) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_form_submission_status ON content_form_submission(status,create_time DESC,id DESC) WHERE delete_time=0;
CREATE INDEX IF NOT EXISTS idx_form_notification_order ON content_form_notification(create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_form_notification_form ON content_form_notification(form_id,create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_form_notification_content ON content_form_notification(content_id,create_time DESC,id DESC);
CREATE INDEX IF NOT EXISTS idx_form_notification_event ON content_form_notification(event,create_time DESC,id DESC);
