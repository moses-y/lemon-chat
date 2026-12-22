package com.lemonchat.model;

/** server policy that determines which local choices can take effect */
public final class ClientCapabilities
{
    public final boolean blockDirectPictures;
    public final boolean blockDirectFiles;
    public final boolean blockChannelPictures;
    public final boolean blockChannelFiles;
    public final boolean avatarUpload;
    public final boolean fileUpload;
    public final boolean pictureUpload;
    private final String pictureScope;
    public final int avatarMaxBytes;
    public final long fileMaxBytes;
    public final long pictureMaxBytes;

    public ClientCapabilities(boolean blockDirectPictures, boolean blockDirectFiles, boolean blockChannelPictures, boolean blockChannelFiles, boolean avatarUpload, boolean fileUpload, boolean pictureUpload, String pictureScope, int avatarMaxBytes, long fileMaxBytes, long pictureMaxBytes)
    {
        this.blockDirectPictures = blockDirectPictures;
        this.blockDirectFiles = blockDirectFiles;
        this.blockChannelPictures = blockChannelPictures;
        this.blockChannelFiles = blockChannelFiles;
        this.avatarUpload = avatarUpload;
        this.fileUpload = fileUpload;
        this.pictureUpload = pictureUpload;
        this.pictureScope = pictureScope;
        this.avatarMaxBytes = avatarMaxBytes;
        this.fileMaxBytes = fileMaxBytes;
        this.pictureMaxBytes = pictureMaxBytes;
    }

    /**
     * Checks whether the selected chat accepts pictures.
     *
     * @param direct true for a private chat
     * @return true when pictures are allowed in this chat
     */
    public boolean allowsPicture(boolean direct)
    {
        return pictureUpload && ("all".equals(pictureScope) || (direct ? "private" : "channel").equals(pictureScope));
    }

    public static ClientCapabilities none()
    {
        return new ClientCapabilities(false, false, false, false, false, false, false, "all", 0, 0, 0);
    }
}
